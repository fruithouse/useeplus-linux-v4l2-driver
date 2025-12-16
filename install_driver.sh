#!/bin/bash
set -e

# Check for root
if [ "$EUID" -ne 0 ]; then 
  echo "Please run as root"
  exit 1
fi

echo "Building driver..."
make clean
make

echo "Installing driver..."
make install

# Check if module is already in /etc/modules
if ! grep -q "^supercamera_v4l2" /etc/modules; then
    echo "Adding supercamera_v4l2 to /etc/modules for auto-loading..."
    echo "supercamera_v4l2" >> /etc/modules
else
    echo "supercamera_v4l2 is already in /etc/modules"
fi

# Load it now
echo "Loading module..."
modprobe supercamera_v4l2 || echo "Warning: Failed to load module immediately. It might load on reboot."

echo "Installation complete! The driver will load automatically on boot."
