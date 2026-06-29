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
#define BUFFER_SIZE (64*1024)
#define MAX_FRAMES 5

// Device structure
struct camera_dev {
    struct usb_device *udev;
    struct usb_interface *interface;
    
    // V4L2 structures
    struct v4l2_device v4l2_dev;
    struct video_device vdev;
    struct vb2_queue queue;
    struct mutex lock; // Guard vdev and queue
    
    // Buffers and Streaming
    struct list_head buf_list; // List of queued buffers
    spinlock_t slock;          // Protects buf_list
    
    // USB Transfer
    struct urb *urb;
    unsigned char *urb_buffer;
    unsigned char connect_cmd[CONNECT_CMD_SIZE];
    
    // State
    unsigned int sequence;
};

// V4L2 Buffer structure
struct camera_buffer {
    struct vb2_v4l2_buffer vb;
    struct list_head list;
};

static inline struct camera_buffer *to_camera_buffer(struct vb2_v4l2_buffer *vbuf)
{
    return container_of(vbuf, struct camera_buffer, vb);
}

// Forward declarations
static int start_streaming_internal(struct camera_dev *dev);
static void stop_streaming_internal(struct camera_dev *dev);

// --------------------------------------------------------------------------
// Videobuf2 Operations
// --------------------------------------------------------------------------

static int queue_setup(struct vb2_queue *q,
                       unsigned int *nbuffers, unsigned int *nplanes,
                       unsigned int sizes[], struct device *alloc_devs[])
{
    // struct camera_dev *dev = vb2_get_drv_priv(q);
    unsigned int size = 640 * 480 * 2; // MJPEG size estimate, safe upper bound

    if (*nplanes)
        return sizes[0] < size ? -EINVAL : 0;

    *nplanes = 1;
    sizes[0] = size;

    return 0;
}

static int buffer_init(struct vb2_buffer *vb)
{
    return 0;
}

static int buffer_prepare(struct vb2_buffer *vb)
{
    struct camera_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
    unsigned int size = 640 * 480 * 2;

    if (vb2_plane_size(vb, 0) < size) {
        dev_err(&dev->udev->dev, "buffer too small (%lu < %u)\n",
             vb2_plane_size(vb, 0), size);
        return -EINVAL;
    }
    
    vb2_set_plane_payload(vb, 0, 0); // Start empty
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
        // Retrieve buffers and give back
        struct camera_buffer *buf, *node;
        unsigned long flags;
        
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

    spin_lock_irqsave(&dev->slock, flags);
    list_for_each_entry_safe(buf, node, &dev->buf_list, list) {
        list_del(&buf->list);
        vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
    }
    spin_unlock_irqrestore(&dev->slock, flags);
}

static const struct vb2_ops camera_vb2_ops = {
    .queue_setup    = queue_setup,
    .buf_init       = buffer_init,
    .buf_prepare    = buffer_prepare,
    .buf_queue      = buffer_queue,
    .start_streaming = start_streaming,
    .stop_streaming = stop_streaming,
    .wait_prepare   = vb2_ops_wait_prepare,
    .wait_finish    = vb2_ops_wait_finish,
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
    f->fmt.pix.width = 640;
    f->fmt.pix.height = 480;
    f->fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    f->fmt.pix.field = V4L2_FIELD_NONE;
    f->fmt.pix.bytesperline = 0;
    f->fmt.pix.sizeimage = 640 * 480 * 2; 
    f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
    return 0;
}

static int vidioc_try_fmt_vid_cap(struct file *file, void *priv,
                                 struct v4l2_format *f)
{
    f->fmt.pix.width = 640;
    f->fmt.pix.height = 480;
    f->fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    f->fmt.pix.field = V4L2_FIELD_NONE;
    f->fmt.pix.bytesperline = 0;
    f->fmt.pix.sizeimage = 640 * 480 * 2;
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
 * At present the driver exposes only a single logical input, so this
 * function always reports input zero.
 */
static int camera_g_input(struct file *file, void *priv,
                          unsigned int *index)
{
    *index = 0;
    return 0;
}

/*
 * Select the active video input.
 *
 * Only input zero is currently supported. Attempts to select any other
 * input are rejected with -EINVAL.
 */
static int camera_s_input(struct file *file, void *priv,
                          unsigned int index)
{
    return (index == 0) ? 0 : -EINVAL;
}

static const struct v4l2_ioctl_ops camera_ioctl_ops = {
    .vidioc_querycap      = vidioc_querycap,
    .vidioc_enum_fmt_vid_cap = vidioc_enum_fmt_vid_cap,
    .vidioc_enum_input = camera_enum_input,
    .vidioc_g_input    = camera_g_input,
    .vidioc_s_input    = camera_s_input,
    .vidioc_g_fmt_vid_cap = vidioc_g_fmt_vid_cap,
    .vidioc_try_fmt_vid_cap = vidioc_try_fmt_vid_cap,
    .vidioc_s_fmt_vid_cap = vidioc_s_fmt_vid_cap,
    .vidioc_reqbufs       = vb2_ioctl_reqbufs,
    .vidioc_create_bufs   = vb2_ioctl_create_bufs,
    .vidioc_prepare_buf   = vb2_ioctl_prepare_buf,
    .vidioc_querybuf      = vb2_ioctl_querybuf,
    .vidioc_qbuf          = vb2_ioctl_qbuf,
    .vidioc_dqbuf         = vb2_ioctl_dqbuf,
    .vidioc_streamon      = vb2_ioctl_streamon,
    .vidioc_streamoff     = vb2_ioctl_streamoff,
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
    
    if (result)
        dev_err(&dev->udev->dev, "Failed to send command: %d\n", result);
    
    return result;
}

static void process_data(struct camera_dev *dev, unsigned char *data, int length)
{
    struct camera_buffer *buf = NULL;
    struct vb2_v4l2_buffer *vbuf;
    unsigned long flags;
    void *vaddr;
    unsigned long bytes_used;
    static int packet_count = 0;
    const int HEADER_SIZE = 12;

    spin_lock_irqsave(&dev->slock, flags);
    if (!list_empty(&dev->buf_list)) {
        buf = list_first_entry(&dev->buf_list, struct camera_buffer, list);
    }
    spin_unlock_irqrestore(&dev->slock, flags);

    if (!buf) {
        // No buffer to write to, drop data
        return;
    }

    vbuf = &buf->vb;
    vaddr = vb2_plane_vaddr(&vbuf->vb2_buf, 0);
    bytes_used = vb2_get_plane_payload(&vbuf->vb2_buf, 0);
    
    // Debug first few packets
    if (packet_count < 10) {
        packet_count++;
    }

    if (length >= 3 && data[0] == 0xaa && data[1] == 0xbb && data[2] == 0x07) {
        // Start of new chunk or frame?
        if (length > HEADER_SIZE) {
            int payload_size = length - HEADER_SIZE;
            
            // If this is a new frame (heuristic: logic from original driver implies
            // we just keep appending until we hit size or EOI). 
            // The original driver had logic to switch frames.
            // Here we are simplified: We append to current vb2 buffer.
            
            if (bytes_used + payload_size > 640*480*2) {
                 // Buffer overflow protection
                 return;
            }

            memcpy(vaddr + bytes_used, data + HEADER_SIZE, payload_size);
            vb2_set_plane_payload(&vbuf->vb2_buf, 0, bytes_used + payload_size);
            bytes_used += payload_size;

            // Check for EOI
             for (int i = 0; i < payload_size - 1; i++) {
                if (data[HEADER_SIZE + i] == 0xFF && data[HEADER_SIZE + i + 1] == 0xD9) {
                    // Frame complete
                    vbuf->vb2_buf.timestamp = ktime_get_ns();
                    vbuf->sequence = dev->sequence++;
                    vbuf->field = V4L2_FIELD_NONE;
                    
                    spin_lock_irqsave(&dev->slock, flags);
                    list_del(&buf->list);
                    spin_unlock_irqrestore(&dev->slock, flags);
                    
                    vb2_buffer_done(&vbuf->vb2_buf, VB2_BUF_STATE_DONE);
                    return; // Done with this packet and buffer
                }
            }
            
            // Also check size threshold essentially like original driver
            if (bytes_used >= 64000) { // Keep original threshold heuristic or wait for EOI?
                 // Original driver: if (frame->size >= 64000 && !frame->ready) frame->ready = true;
                 // We should probably rely on EOI but if that's unreliable, this is a fallback.
                 // For now, let's trust EOI or if we fill the buffer.
            }
        }
    } else {
        // Continue appending data if we have started a frame?
        // Original driver: "Still log invalid headers but continue processing the data"
         if (bytes_used + length <= 640*480*2) {
            memcpy(vaddr + bytes_used, data, length);
            vb2_set_plane_payload(&vbuf->vb2_buf, 0, bytes_used + length);
        }
    }
}

static void camera_urb_complete(struct urb *urb)
{
    struct camera_dev *dev = urb->context;
    int status = urb->status;

    if (status) {
        if (!(status == -ENOENT || status == -ECONNRESET || status == -ESHUTDOWN)) {
            dev_err(&dev->udev->dev, "URB error %d\n", status);
        }
        return;
    }

    if (urb->actual_length > 0) {
        process_data(dev, dev->urb_buffer, urb->actual_length);
    }

    // Resubmit URB
    usb_submit_urb(urb, GFP_ATOMIC);
}

static int start_streaming_internal(struct camera_dev *dev)
{
    int result;

    result = usb_set_interface(dev->udev, INTERFACE_NUM, 1);
    if (result) return result;

    result = send_command(dev, dev->connect_cmd, CONNECT_CMD_SIZE);
    if (result) return result;

    dev->urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!dev->urb) return -ENOMEM;

    dev->urb_buffer = kmalloc(BUFFER_SIZE, GFP_KERNEL);
    if (!dev->urb_buffer) {
        usb_free_urb(dev->urb);
        dev->urb = NULL;
        return -ENOMEM;
    }

    usb_fill_bulk_urb(dev->urb, dev->udev, usb_rcvbulkpipe(dev->udev, EP_IN),
                      dev->urb_buffer, BUFFER_SIZE, camera_urb_complete, dev);

    result = usb_submit_urb(dev->urb, GFP_KERNEL);
    if (result) {
        kfree(dev->urb_buffer);
        usb_free_urb(dev->urb);
        dev->urb = NULL;
        return result;
    }

    return 0;
}

static void stop_streaming_internal(struct camera_dev *dev)
{
    if (dev->urb) {
        usb_kill_urb(dev->urb);
        usb_free_urb(dev->urb);
        dev->urb = NULL;
        kfree(dev->urb_buffer);
        dev->urb_buffer = NULL;
    }
    usb_set_interface(dev->udev, INTERFACE_NUM, 0);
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

    if (!dev) return;

    dev_info(&interface->dev, "Camera disconnected\n");
    
    // Stop any active transfers
    mutex_lock(&dev->lock);
    stop_streaming_internal(dev);
    mutex_unlock(&dev->lock);

    video_unregister_device(&dev->vdev);
    v4l2_device_unregister(&dev->v4l2_dev);
    // memory freed in camera_vdev_release
}

static int camera_probe(struct usb_interface *interface, const struct usb_device_id *id)
{
    struct camera_dev *dev;
    int ret;

    if (interface->cur_altsetting->desc.bInterfaceNumber != INTERFACE_NUM)
        return -ENODEV;

    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return -ENOMEM;

    dev->udev = usb_get_dev(interface_to_usbdev(interface));
    dev->interface = interface;
    mutex_init(&dev->lock);
    spin_lock_init(&dev->slock);
    INIT_LIST_HEAD(&dev->buf_list);
    
    // Command Init
    dev->connect_cmd[0] = 0xbb;
    dev->connect_cmd[1] = 0xaa;
    dev->connect_cmd[2] = 0x05;
    dev->connect_cmd[3] = 0x00;
    dev->connect_cmd[4] = 0x00;

    // V4L2 Device Register
    ret = v4l2_device_register(&interface->dev, &dev->v4l2_dev);
    if (ret) goto err_free;

    // Videobuf2 Queue Init
    dev->queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    dev->queue.io_modes = VB2_MMAP | VB2_USERPTR | VB2_READ;
    dev->queue.drv_priv = dev;
    dev->queue.buf_struct_size = sizeof(struct camera_buffer);
    dev->queue.ops = &camera_vb2_ops;
    dev->queue.mem_ops = &vb2_vmalloc_memops;
    dev->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    dev->queue.lock = &dev->lock;
    dev->queue.min_queued_buffers = 2; // Need at least 2 buffers
    
    ret = vb2_queue_init(&dev->queue);
    if (ret) goto err_v4l2;

    // Video Device Init
    dev->vdev.v4l2_dev = &dev->v4l2_dev;
    dev->vdev.queue = &dev->queue;
    dev->vdev.fops = &camera_fops;
    dev->vdev.ioctl_ops = &camera_ioctl_ops;
    dev->vdev.release = camera_vdev_release;
    dev->vdev.lock = &dev->lock;
    dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
    strscpy(dev->vdev.name, "supercamera", sizeof(dev->vdev.name));
    video_set_drvdata(&dev->vdev, dev);

    ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
    if (ret) {
        dev_err(&interface->dev, "Failed to register video device\n");
        goto err_v4l2;
    }

    usb_set_intfdata(interface, dev);
    dev_info(&interface->dev, "V4L2 Camera registered as /dev/video%d\n", dev->vdev.num);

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
