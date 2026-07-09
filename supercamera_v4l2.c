#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/usb.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define VENDOR_ID  0x2ce3
#define PRODUCT_ID 0x3828

#define INTERFACE_NUM 1
#define EP_IN  0x81
#define EP_OUT 0x01

#define CONNECT_CMD_SIZE 5

/*
 * The camera sends proprietary packets over a USB bulk endpoint.  The
 * reverse-engineered packet format used by the original simple driver has a
 * 12-byte packet header followed by MJPEG payload data.
 */
#define CAMERA_PACKET_HEADER_SIZE 12

/*
 * Size of the URB transfer buffer.  This matches the original simple driver.
 */
#define BUFFER_SIZE (64 * 1024)

/*
 * The driver currently exposes a fixed 640x480 MJPEG stream.  The buffer
 * size advertised to V4L2 is deliberately larger than the USB transfer buffer
 * so that userspace buffers can hold a complete compressed frame.
 */
#define FRAME_WIDTH  640
#define FRAME_HEIGHT 480
#define FRAME_BUFFER_SIZE (FRAME_WIDTH * FRAME_HEIGHT * 2)

struct camera_dev {
    struct usb_device *udev;
    struct usb_interface *interface;

    /* V4L2 objects. */
    struct v4l2_device v4l2_dev;
    struct video_device vdev;
    struct vb2_queue queue;
    struct mutex lock;

    /* Videobuf2 buffers queued by userspace and ready to be filled. */
    struct list_head buf_list;
    spinlock_t slock;

    /* USB transfer state. */
    struct urb *urb;
    unsigned char *urb_buffer;
    unsigned char connect_cmd[CONNECT_CMD_SIZE];

    /* Capture state. */
    unsigned int sequence;

    /*
     * The URB completion handler resubmits the URB while this flag is true.
     * It must be set before the first usb_submit_urb(), otherwise a fast first
     * completion can observe streaming == false and the capture stream will
     * stop after a single URB.
     */
    bool streaming;
};

struct camera_buffer {
    struct vb2_v4l2_buffer vb;
    struct list_head list;
};

static inline struct camera_buffer *to_camera_buffer(struct vb2_v4l2_buffer *vbuf)
{
    return container_of(vbuf, struct camera_buffer, vb);
}

static int start_streaming_internal(struct camera_dev *dev);
static void stop_streaming_internal(struct camera_dev *dev);

// --------------------------------------------------------------------------
// Videobuf2 Operations
// --------------------------------------------------------------------------

static int queue_setup(struct vb2_queue *q,
                       unsigned int *nbuffers, unsigned int *nplanes,
                       unsigned int sizes[], struct device *alloc_devs[])
{
    if (*nplanes)
        return sizes[0] < FRAME_BUFFER_SIZE ? -EINVAL : 0;

    *nplanes = 1;
    sizes[0] = FRAME_BUFFER_SIZE;

    return 0;
}

static int buffer_init(struct vb2_buffer *vb)
{
    return 0;
}

static int buffer_prepare(struct vb2_buffer *vb)
{
    struct camera_dev *dev = vb2_get_drv_priv(vb->vb2_queue);

    if (vb2_plane_size(vb, 0) < FRAME_BUFFER_SIZE) {
        dev_err(&dev->udev->dev, "buffer too small (%lu < %u)\n",
                vb2_plane_size(vb, 0), FRAME_BUFFER_SIZE);
        return -EINVAL;
    }

    vb2_set_plane_payload(vb, 0, 0);
    return 0;
}

static void buffer_queue(struct vb2_buffer *vb)
{
    struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
    struct camera_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
    struct camera_buffer *buf = to_camera_buffer(vbuf);
    unsigned long flags;

    spin_lock_irqsave(&dev->slock, flags);
    list_add_tail(&buf->list, &dev->buf_list);
    spin_unlock_irqrestore(&dev->slock, flags);
}

static int start_streaming(struct vb2_queue *q, unsigned int count)
{
    struct camera_dev *dev = vb2_get_drv_priv(q);
    int ret;

    dev->sequence = 0;

    ret = start_streaming_internal(dev);
    if (ret) {
        struct camera_buffer *buf, *node;
        unsigned long flags;

        /* Return any buffers that userspace queued before STREAMON failed. */
        spin_lock_irqsave(&dev->slock, flags);
        list_for_each_entry_safe(buf, node, &dev->buf_list, list) {
            list_del(&buf->list);
            vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_QUEUED);
        }
        spin_unlock_irqrestore(&dev->slock, flags);
    }

    return ret;
}

static void stop_streaming(struct vb2_queue *q)
{
    struct camera_dev *dev = vb2_get_drv_priv(q);
    struct camera_buffer *buf, *node;
    unsigned long flags;

    stop_streaming_internal(dev);

    /*
     * Any buffers still owned by the driver will never receive more USB data,
     * so return them to videobuf2 with an error state.
     */
    spin_lock_irqsave(&dev->slock, flags);
    list_for_each_entry_safe(buf, node, &dev->buf_list, list) {
        list_del(&buf->list);
        vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
    }
    spin_unlock_irqrestore(&dev->slock, flags);
}

static const struct vb2_ops camera_vb2_ops = {
    .queue_setup     = queue_setup,
    .buf_init        = buffer_init,
    .buf_prepare     = buffer_prepare,
    .buf_queue       = buffer_queue,
    .start_streaming = start_streaming,
    .stop_streaming  = stop_streaming,
    .wait_prepare    = vb2_ops_wait_prepare,
    .wait_finish     = vb2_ops_wait_finish,
};

// --------------------------------------------------------------------------
// V4L2 IOCTLs
// --------------------------------------------------------------------------

static int vidioc_querycap(struct file *file, void *priv,
                           struct v4l2_capability *cap)
{
    struct camera_dev *dev = video_drvdata(file);

    strscpy(cap->driver, "supercamera", sizeof(cap->driver));
    strscpy(cap->card, "Super Camera", sizeof(cap->card));
    usb_make_path(dev->udev, cap->bus_info, sizeof(cap->bus_info));
    return 0;
}

static int vidioc_enum_fmt_vid_cap(struct file *file, void *priv,
                                   struct v4l2_fmtdesc *f)
{
    if (f->index > 0)
        return -EINVAL;

    f->pixelformat = V4L2_PIX_FMT_MJPEG;
    return 0;
}

static int vidioc_g_fmt_vid_cap(struct file *file, void *priv,
                                struct v4l2_format *f)
{
    f->fmt.pix.width = FRAME_WIDTH;
    f->fmt.pix.height = FRAME_HEIGHT;
    f->fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    f->fmt.pix.field = V4L2_FIELD_NONE;
    f->fmt.pix.bytesperline = 0;
    f->fmt.pix.sizeimage = FRAME_BUFFER_SIZE;
    f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
    return 0;
}

static int vidioc_try_fmt_vid_cap(struct file *file, void *priv,
                                  struct v4l2_format *f)
{
    f->fmt.pix.width = FRAME_WIDTH;
    f->fmt.pix.height = FRAME_HEIGHT;
    f->fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    f->fmt.pix.field = V4L2_FIELD_NONE;
    f->fmt.pix.bytesperline = 0;
    f->fmt.pix.sizeimage = FRAME_BUFFER_SIZE;
    f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
    return 0;
}

static int vidioc_s_fmt_vid_cap(struct file *file, void *priv,
                                struct v4l2_format *f)
{
    return vidioc_try_fmt_vid_cap(file, priv, f);
}

/*
 * Enumerate the available video inputs.
 *
 * V4L2 applications commonly query the available inputs during device
 * initialisation, even for simple USB cameras.
 *
 * The UseePlus protocol does not currently expose lens selection and this
 * driver therefore presents a single logical camera input. Some hardware
 * variants are known to have two physical lenses, but they are not yet
 * represented as separate V4L2 inputs.
 */
static int camera_enum_input(struct file *file, void *priv,
                             struct v4l2_input *inp)
{
    if (inp->index != 0)
        return -EINVAL;

    memset(inp, 0, sizeof(*inp));
    inp->index = 0;
    inp->type = V4L2_INPUT_TYPE_CAMERA;
    strscpy(inp->name, "Supercamera", sizeof(inp->name));

    return 0;
}

/*
 * Return the currently selected input.
 *
 * At present the driver exposes only a single logical input, so this function
 * always reports input zero.
 */
static int camera_g_input(struct file *file, void *priv, unsigned int *index)
{
    *index = 0;
    return 0;
}

/*
 * Select the active video input.
 *
 * Only input zero is currently supported. Attempts to select any other input
 * are rejected with -EINVAL.
 */
static int camera_s_input(struct file *file, void *priv, unsigned int index)
{
    return (index == 0) ? 0 : -EINVAL;
}

static const struct v4l2_ioctl_ops camera_ioctl_ops = {
    .vidioc_querycap         = vidioc_querycap,
    .vidioc_enum_fmt_vid_cap = vidioc_enum_fmt_vid_cap,
    .vidioc_enum_input       = camera_enum_input,
    .vidioc_g_input          = camera_g_input,
    .vidioc_s_input          = camera_s_input,
    .vidioc_g_fmt_vid_cap    = vidioc_g_fmt_vid_cap,
    .vidioc_try_fmt_vid_cap  = vidioc_try_fmt_vid_cap,
    .vidioc_s_fmt_vid_cap    = vidioc_s_fmt_vid_cap,
    .vidioc_reqbufs          = vb2_ioctl_reqbufs,
    .vidioc_create_bufs      = vb2_ioctl_create_bufs,
    .vidioc_prepare_buf      = vb2_ioctl_prepare_buf,
    .vidioc_querybuf         = vb2_ioctl_querybuf,
    .vidioc_qbuf             = vb2_ioctl_qbuf,
    .vidioc_dqbuf            = vb2_ioctl_dqbuf,
    .vidioc_streamon         = vb2_ioctl_streamon,
    .vidioc_streamoff        = vb2_ioctl_streamoff,
};

// --------------------------------------------------------------------------
// File Operations
// --------------------------------------------------------------------------

static const struct v4l2_file_operations camera_fops = {
    .owner          = THIS_MODULE,
    .open           = v4l2_fh_open,
    .release        = vb2_fop_release,
    .read           = vb2_fop_read,
    .poll           = vb2_fop_poll,
    .mmap           = vb2_fop_mmap,
    .unlocked_ioctl = video_ioctl2,
};

// --------------------------------------------------------------------------
// USB / Data Processing
// --------------------------------------------------------------------------

static int send_command(struct camera_dev *dev, unsigned char *data, int len)
{
    int actual_length;
    int result;

    result = usb_bulk_msg(dev->udev, usb_sndbulkpipe(dev->udev, EP_OUT),
                          data, len, &actual_length, 5000);
    if (result) {
        dev_err(&dev->udev->dev, "Failed to send command: %d\n", result);
        return result;
    }

    if (actual_length != len)
        dev_warn(&dev->udev->dev, "Short command write (%d / %d)\n",
                 actual_length, len);

    return 0;
}

static void process_data(struct camera_dev *dev, unsigned char *data, int length)
{
    struct camera_buffer *buf = NULL;
    struct vb2_v4l2_buffer *vbuf;
    unsigned long flags;
    void *vaddr;
    unsigned long bytes_used;

    spin_lock_irqsave(&dev->slock, flags);
    if (!list_empty(&dev->buf_list))
        buf = list_first_entry(&dev->buf_list, struct camera_buffer, list);
    spin_unlock_irqrestore(&dev->slock, flags);

    if (!buf)
        return;

    vbuf = &buf->vb;
    vaddr = vb2_plane_vaddr(&vbuf->vb2_buf, 0);
    bytes_used = vb2_get_plane_payload(&vbuf->vb2_buf, 0);

    /*
     * The camera stream is packetised.  Packets normally begin with the
     * reverse-engineered aa bb 07 header.  When the header is present, skip
     * the 12-byte packet header and append only MJPEG payload bytes.
     */
    if (length >= 3 && data[0] == 0xaa && data[1] == 0xbb && data[2] == 0x07) {
        if (length > CAMERA_PACKET_HEADER_SIZE) {
            int payload_size = length - CAMERA_PACKET_HEADER_SIZE;

            if (bytes_used + payload_size > FRAME_BUFFER_SIZE)
                return;

            memcpy(vaddr + bytes_used, data + CAMERA_PACKET_HEADER_SIZE, payload_size);
            vb2_set_plane_payload(&vbuf->vb2_buf, 0, bytes_used + payload_size);
            bytes_used += payload_size;

            /*
             * Complete the V4L2 buffer when a JPEG End Of Image marker is
             * seen in the packet payload.  Once vb2_buffer_done() is called,
             * ownership of the buffer returns to videobuf2/userspace and the
             * driver must not touch it again.
             */
            for (int i = 0; i < payload_size - 1; i++) {
                if (data[CAMERA_PACKET_HEADER_SIZE + i] == 0xff &&
                    data[CAMERA_PACKET_HEADER_SIZE + i + 1] == 0xd9) {
                    vbuf->vb2_buf.timestamp = ktime_get_ns();
                    vbuf->sequence = dev->sequence++;
                    vbuf->field = V4L2_FIELD_NONE;

                    spin_lock_irqsave(&dev->slock, flags);
                    list_del(&buf->list);
                    spin_unlock_irqrestore(&dev->slock, flags);

                    vb2_buffer_done(&vbuf->vb2_buf, VB2_BUF_STATE_DONE);
                    return;
                }
            }
        }
    } else {
        /*
         * The original simple driver also appended data from packets whose
         * headers did not match.  Retain that forgiving behaviour so that a
         * frame can continue if the stream is entered mid-packet.
         */
        if (bytes_used + length <= FRAME_BUFFER_SIZE) {
            memcpy(vaddr + bytes_used, data, length);
            vb2_set_plane_payload(&vbuf->vb2_buf, 0, bytes_used + length);
        }
    }
}

static void camera_urb_complete(struct urb *urb)
{
    struct camera_dev *dev = urb->context;
    int status = urb->status;
    int result;

    if (status) {
        if (!(status == -ENOENT || status == -ECONNRESET || status == -ESHUTDOWN))
            dev_err(&dev->udev->dev, "URB error %d\n", status);
        return;
    }

    if (urb->actual_length > 0)
        process_data(dev, dev->urb_buffer, urb->actual_length);

    /*
     * Keep the USB bulk transfer chain alive while streaming.  The streaming
     * flag is set before the first URB is submitted, so even a very fast first
     * completion will resubmit correctly.
     */
    if (dev->streaming) {
        result = usb_submit_urb(urb, GFP_ATOMIC);
        if (result)
            dev_err(&dev->udev->dev, "URB resubmit failed: %d\n", result);
    }
}

static int start_streaming_internal(struct camera_dev *dev)
{
    int result;

    result = usb_set_interface(dev->udev, INTERFACE_NUM, 1);
    if (result)
        return result;

    result = send_command(dev, dev->connect_cmd, CONNECT_CMD_SIZE);
    if (result)
        return result;

    dev->urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!dev->urb)
        return -ENOMEM;

    dev->urb_buffer = kmalloc(BUFFER_SIZE, GFP_KERNEL);
    if (!dev->urb_buffer) {
        usb_free_urb(dev->urb);
        dev->urb = NULL;
        return -ENOMEM;
    }

    usb_fill_bulk_urb(dev->urb, dev->udev, usb_rcvbulkpipe(dev->udev, EP_IN),
                      dev->urb_buffer, BUFFER_SIZE, camera_urb_complete, dev);

    /*
     * Mark streaming active before submitting the first URB.
     *
     * Some devices deliver the first completion immediately.  If the flag is
     * not set before usb_submit_urb(), the completion handler can decide not
     * to resubmit, leaving later STREAMON attempts with no incoming data.
     */
    dev->streaming = true;

    result = usb_submit_urb(dev->urb, GFP_KERNEL);
    if (result) {
        dev->streaming = false;
        dev_err(&dev->udev->dev, "usb_submit_urb failed: %d\n", result);
        kfree(dev->urb_buffer);
        usb_free_urb(dev->urb);
        dev->urb = NULL;
        dev->urb_buffer = NULL;
        return result;
    }

    return 0;
}

static void stop_streaming_internal(struct camera_dev *dev)
{
    if (!dev->streaming)
        return;

    dev->streaming = false;

    if (dev->urb) {
        usb_kill_urb(dev->urb);
        usb_free_urb(dev->urb);
        dev->urb = NULL;
    }

    kfree(dev->urb_buffer);
    dev->urb_buffer = NULL;

    /*
     * Deliberately leave interface altsetting 1 selected between streams.
     *
     * During testing, the camera restarted reliably when the streaming flag
     * race was fixed and the interface was left selected.  Returning to
     * altsetting 0 can be retested separately; keeping this behaviour in its
     * own commit makes any later change easy to review.
     */
}

// --------------------------------------------------------------------------
// Initialization
// --------------------------------------------------------------------------

static void camera_vdev_release(struct video_device *vdev)
{
    struct camera_dev *dev = video_get_drvdata(vdev);

    usb_put_dev(dev->udev);
    kfree(dev);
}

static void camera_disconnect(struct usb_interface *interface)
{
    struct camera_dev *dev = usb_get_intfdata(interface);

    if (!dev)
        return;

    mutex_lock(&dev->lock);
    stop_streaming_internal(dev);
    mutex_unlock(&dev->lock);

    video_unregister_device(&dev->vdev);
    v4l2_device_unregister(&dev->v4l2_dev);
    /* Device memory is freed by camera_vdev_release(). */
}

static int camera_probe(struct usb_interface *interface, const struct usb_device_id *id)
{
    struct camera_dev *dev;
    int ret;

    if (interface->cur_altsetting->desc.bInterfaceNumber != INTERFACE_NUM)
        return -ENODEV;

    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->udev = usb_get_dev(interface_to_usbdev(interface));
    dev->interface = interface;
    mutex_init(&dev->lock);
    spin_lock_init(&dev->slock);
    INIT_LIST_HEAD(&dev->buf_list);

    /* Reverse-engineered start command used by the original simple driver. */
    dev->connect_cmd[0] = 0xbb;
    dev->connect_cmd[1] = 0xaa;
    dev->connect_cmd[2] = 0x05;
    dev->connect_cmd[3] = 0x00;
    dev->connect_cmd[4] = 0x00;

    ret = v4l2_device_register(&interface->dev, &dev->v4l2_dev);
    if (ret)
        goto err_free;

    dev->queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    dev->queue.io_modes = VB2_MMAP | VB2_USERPTR | VB2_READ;
    dev->queue.drv_priv = dev;
    dev->queue.buf_struct_size = sizeof(struct camera_buffer);
    dev->queue.ops = &camera_vb2_ops;
    dev->queue.mem_ops = &vb2_vmalloc_memops;
    dev->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    dev->queue.lock = &dev->lock;
    dev->queue.min_queued_buffers = 2;

    ret = vb2_queue_init(&dev->queue);
    if (ret)
        goto err_v4l2;

    dev->vdev.v4l2_dev = &dev->v4l2_dev;
    dev->vdev.queue = &dev->queue;
    dev->vdev.fops = &camera_fops;
    dev->vdev.ioctl_ops = &camera_ioctl_ops;
    dev->vdev.release = camera_vdev_release;
    dev->vdev.lock = &dev->lock;
    dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE |
                            V4L2_CAP_STREAMING |
                            V4L2_CAP_READWRITE;
    strscpy(dev->vdev.name, "supercamera", sizeof(dev->vdev.name));
    video_set_drvdata(&dev->vdev, dev);

    ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
    if (ret) {
        dev_err(&interface->dev, "Failed to register video device\n");
        goto err_v4l2;
    }

    usb_set_intfdata(interface, dev);
    return 0;

err_v4l2:
    v4l2_device_unregister(&dev->v4l2_dev);
err_free:
    usb_put_dev(dev->udev);
    kfree(dev);
    return ret;
}

static const struct usb_device_id camera_id_table[] = {
    { USB_DEVICE(VENDOR_ID, PRODUCT_ID) },
    {}
};
MODULE_DEVICE_TABLE(usb, camera_id_table);

static struct usb_driver camera_driver = {
    .name = "supercamera",
    .probe = camera_probe,
    .disconnect = camera_disconnect,
    .id_table = camera_id_table,
};

module_usb_driver(camera_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Antigravity");
MODULE_DESCRIPTION("V4L2 USB camera driver for Supercamera");
