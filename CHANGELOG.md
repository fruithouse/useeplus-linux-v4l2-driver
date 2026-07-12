# Changelog

## v0.2

### Added

- Linux 6.8 videobuf2 compatibility.
- Support for the single logical V4L2 input exposed by the driver.
- Development and protocol-analysis notes.
- Documentation of current JPEG framing and frame-timing limitations.

### Fixed

- Restored the explicit streaming-state handling used by the original
  driver.
- Repeated `STREAMON` / `STREAMOFF` cycles now work without physically
  reconnecting the camera.

### Known limitations

- JPEG framing can produce FFmpeg warnings such as `overread`,
  `EOI missing`, and `EOI before SOF`.
- `VIDIOC_G_PARM` is not implemented, so recorded video timing may be
  incorrect.

## v0.1

Initial V4L2 port by ollyoid, based on the original SuperCamera Linux
driver and its protocol implementation.

### Features

- Registers the device as a V4L2 capture device.
- Exposes MJPEG capture through `/dev/videoX`.

### Known limitations

- Did not build against the Linux 6.8 videobuf2 API without modification.
- Streaming lifecycle and application compatibility were incomplete.
