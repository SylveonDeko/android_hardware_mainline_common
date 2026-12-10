# Mainline Health HAL

Android Health HAL for devices running a mainline Linux kernel.

## Overview

This HAL is the AOSP default implementation
(`hardware/interfaces/health/aidl/default`) with the periodic battery poll
made configurable. The default HAL arms a `CLOCK_BOOTTIME_ALARM` timer that
wakes the device every 60 seconds while charging and every 10 minutes on
battery, even from deep sleep. On devices whose power supply drivers report
changes through uevents, that poll only costs power.

## Architecture

```
mainline/
├── Android.bp                                  # Build configuration
├── main.cpp                                    # Service entry point
├── android.hardware.health-service.mainline.rc    # Init service definitions
├── android.hardware.health-service.mainline.xml   # VINTF manifest fragment
└── README.md                                   # This file
```

## How It Works

The HAL reads the poll intervals from the properties below before starting
the AOSP health loop. Everything else, including charger mode with
`--charger`, behaves like the default HAL.

## Configuration

| Property | Default | Meaning |
|----------|---------|---------|
| `ro.vendor.health.periodic_chores_interval_fast` | `60` | Poll interval in seconds while a charger is connected, and while the device is awake |
| `ro.vendor.health.periodic_chores_interval_slow` | `600` | Poll interval in seconds on battery |

Set an interval to `-1` to disable that poll. Battery updates then come only
from power supply uevents, so only do this when the kernel drivers send them,
for example on fuel gauge alerts and charger state changes.

```make
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.health.periodic_chores_interval_fast=-1 \
    ro.vendor.health.periodic_chores_interval_slow=-1
```

## Enabling

```make
TARGET_HEALTH_HAL := mainline
```

This also installs the AOSP recovery health HAL and the charger images.
