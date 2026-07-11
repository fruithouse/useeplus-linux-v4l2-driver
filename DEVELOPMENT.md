# Patch 0001 - Linux 6.8 vb2 compatibility

## Summary

Linux 6.8 renamed the videobuf2 queue field
`min_buffers_needed` to `min_queued_buffers`.
This patch updates the driver accordingly with no intended
behavioural changes.

# Patch 0002 - Streaming lifecycle

## Problem

After stopping capture the camera would not stream again until the USB
device was physically disconnected and reconnected.

## Cause

During the V4L2 refactoring, the explicit streaming state used by the
original driver was lost. As a result, the URB completion handler could
continue to resubmit capture URBs while streaming was being stopped,
leaving the camera in an inconsistent state.

## Solution

Restore explicit streaming state management, following the approach
used by the original driver.

The URB completion handler now exits immediately once streaming has
been disabled.

Streaming is enabled only after the initial capture URB has been
successfully submitted, and is cleared before `usb_kill_urb()` is
called during `STREAMOFF`.

## Result

Repeated `STREAMON` / `STREAMOFF` cycles now work correctly without
disconnecting the USB device.

## Test

- `ffplay` start
- quit
- `ffplay` start again
- repeated multiple times
- no USB reconnect required


