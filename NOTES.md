# NOTES.md

## Current status

The driver is functional as a V4L2 device.

Implemented:
- Linux 6.8 compatibility.
- vb2 queue support.
- MJPEG capture.
- Repeated STREAMON/STREAMOFF without reconnecting the camera.

Known issues:
- Occasional FFmpeg "overread 8".
- Occasional "EOI before SOF".
- JPEG framing still under investigation.

## Current limitations

### Frame timing

The driver does not currently implement `VIDIOC_G_PARM`, so V4L2
applications cannot determine the camera's nominal frame rate.

Observed behaviour:

- `ffplay` displays:

  ```
  ioctl(VIDIOC_G_PARM): Inappropriate ioctl for device
  Time per frame unknown
  ```

- Live preview works correctly despite this.

- Video recorded with `ffmpeg` may play back at the wrong speed unless
  the input frame rate is specified explicitly.

For example, during current testing:

```bash
ffmpeg -f v4l2 -framerate 11 -i /dev/video2 -c:v copy output.mkv
```

because we don't yet know that 11 fps is the Ccorrect" value.

Determining the camera's true frame rate and implementing
`VIDIOC_G_PARM` remains future work.

## Protocol analysis notes

The protocol implementation was largely completed by the original author of this repository.

The work in this fork to date has concentrated on producing a robust V4L2
driver rather than further protocol analysis.

Any additional protocol observations should be recorded here until they
are sufficiently well understood to justify formal documentation.