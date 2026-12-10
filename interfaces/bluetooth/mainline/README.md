# Mainline Bluetooth HAL

Android Bluetooth HCI HAL for devices running a mainline Linux kernel.

## Overview

This HAL is based on the AOSP default implementation
(`hardware/interfaces/bluetooth/aidl/default`). It passes HCI traffic
between the Android Bluetooth stack and the controller, and adds a sleep
mode for Broadcom and Cypress controllers that support Triggered Broadcom
Fast Connect (TBFC).

With TBFC sleep on, the controller stops page scanning and only accepts the
TBFC trigger that controllers such as Nintendo Joy-Cons send when their HOME
button is pressed. Other buttons page the host as usual, find no page scan,
and give up, so they never wake the device.

## Architecture

```
mainline/
├── Android.bp                                    # Build configuration
├── service.cpp                                   # Service entry point
├── BluetoothHci.cpp                              # IBluetoothHci AIDL implementation
├── BluetoothHci.h
├── net_bluetooth_mgmt.cpp                        # Linux HCI user channel setup
├── net_bluetooth_mgmt.h
├── android.hardware.bluetooth-service.mainline.rc   # Init service definition
├── android.hardware.bluetooth-service.mainline.xml  # VINTF manifest fragment
└── README.md                                     # This file
```

## How It Works

1. **Transport**: The HAL opens the controller through the Linux HCI user
   channel. If that fails, it falls back to the serial device named by
   `vendor.ser.bt-uart`.

2. **Controller detection**: The HAL reads the manufacturer from the stack's
   own HCI Read Local Version reply. TBFC is only considered for Broadcom
   (`0x000f`) and Cypress (`0x0131`) controllers.

3. **TBFC probe**: The first time sleep is requested, the HAL sends the
   Broadcom TBFC read parameters command (`0xfcc3`) and caches whether the
   controller accepted it. Controllers that reject it, or don't answer within
   500 ms, keep normal page scan during sleep.

4. **Sleep**: When `vendor.bluetooth.sleep` becomes `1`, the HAL disables page
   scan and enables TBFC scan (`0xfcfa`). While asleep, scan enable commands
   from the stack are recorded but sent with scanning disabled. When the
   property becomes `0`, the HAL disables TBFC scan and restores the last scan
   setting the stack asked for.

5. **Own commands**: Command Complete and Command Status events for commands
   the HAL sends itself are not forwarded to the stack.

## Configuration

### Sleep trigger

The HAL does not decide when the device is asleep. Something on the device,
normally the power HAL, has to set `vendor.bluetooth.sleep` to `1` when the
display turns off and back to `0` when the device becomes interactive. With
the AIDL power HAL, a property node on the `INTERACTIVE` hint does this:

```json
"Nodes": [
    {
        "Name": "BluetoothSleep",
        "Path": "vendor.bluetooth.sleep",
        "Values": ["0", "1"],
        "DefaultIndex": 1,
        "Type": "Property"
    }
],
"Actions": [
    { "PowerHint": "INTERACTIVE", "Node": "BluetoothSleep", "Duration": 0, "Value": "0" }
]
```

The device's power HAL domain needs
`set_prop(hal_power_default, vendor_bluetooth_prop)`. Devices that never set
the property get the AOSP default behavior.

### Serial fallback

```
vendor.ser.bt-uart=/dev/ttyS1
```

## Enabling

```make
TARGET_BLUETOOTH_HAL := mainline
```
