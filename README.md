# SuperCamera Linux Driver (V4L2)

> [!NOTE]
> **Vibe Coded**: This driver was written with ~vibes~ and AI. 
> **Attribution**: This repository is a fork of the original work which did all the hard work decoding the custom protocol. We have refactored it to be a compliant V4L2 driver.

This is a Linux V4L2 driver for the "SuperCamera" (Geek szitman, ID 0x2ce3:0x3828). It exposes the camera as a standard `/dev/videoX` V4L2 capture device. The camera produces MJPEG images carried over a proprietary USB bulk protocol which the driver translates into standard V4L2 video buffers.

## Device Specifications

- **Vendor ID**: 0x2ce3 (Geek szitman)
- **Product ID**: 0x3828 (supercamera)
- **USB Version**: 2.0
- **Protocol**: Proprietary, unwrapped into standard MJPEG for V4L2.

## Installation

### Prerequisites
You need kernel headers installed for your current kernel:
```bash
sudo apt-get install linux-headers-$(uname -r) build-essential
```

### Build and Install
Run the provided installation script:

```bash
chmod +x install_driver.sh
sudo ./install_driver.sh
```

Or manually:

```bash
make
sudo make install
sudo depmod -a
sudo modprobe supercamera_v4l2
```

## Internal Details

The driver initializes the camera with a magic sequence (`BB AA 05 00 00`) and reads bulk transfers carrying MJPEG data.
It acts as a bridge, translating the proprietary USB stream into standard V4L2 video buffers so you can use standard tools like `v4l2-ctl`, `ffmpeg`, or `obs`.

## License

GPL

## Examples
```bash
ffplay -f v4l2 -i /dev/videoX
```

```bash
ffmpeg -f v4l2 -i /dev/videoX out.mjpeg 
```

## Current Status

The driver currently supports:

- Linux 6.8 kernels
- Standard V4L2 applications
- MJPEG capture
- Multiple open/close streaming cycles without reconnecting the camera

Known limitations:

- JPEG frame assembly is still under refinement.
- Some decoders report occasional JPEG framing warnings
  (for example "overread", "EOI missing", or
  "Found EOI before any SOF").
- VIDIOC_G_PARM is not yet implemented.

