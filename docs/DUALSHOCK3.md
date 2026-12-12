# DualShock 3 and touchpadless controllers

KytyPlus presents a standard virtual DualSense to PS5 games through libScePad,
including the controller type query. The physical device is still owned by SDL3;
native DualSense-only output is not sent to older controllers.

With the default gamepad mappings, or a saved profile retaining Back=GyroToggle
and Touchpad=TouchPad, devices without a touchpad button receive:

- Select / Back / View: virtual touchpad press with a simulated finger, released
  when the physical button is released.
- Start / Menu: Options.
- PS / Guide: toggle right-stick motion emulation if no native gyro is exposed.
  Some host drivers or operating systems consume the Guide button. A custom
  GyroToggle binding is an alternative.
- Actual motion sensors: SDL sensor reports are forwarded. If the host exposes
  acceleration but not a gyro, gravity provides relative pitch/roll orientation
  after a stable sample. Absolute yaw and measured angular velocity cannot be
  recovered from acceleration alone. Stick emulation overrides physical tilt
  until toggled off.

Real touchpad devices keep their normal mappings; explicitly different custom
mappings and disabled gamepad input remain respected.

On Windows, connect the pad over USB first. SDL3 must recognize it as a gamepad;
some Windows installations require a compatible host driver such as DsHidMini
(https://docs.nefarius.at/projects/DsHidMini/). No system-wide virtual controller
or DS4Windows is required by KytyPlus itself, and the emulator does not install a
kernel driver. If a host wrapper presents the device as an actual touchpad-capable
controller, use a custom Select/Back to TouchPad mapping where needed.

For diagnosis, check the log line `Host pad id=...` for the reported host
controller type and acceleration/gyro capabilities. Test press and release of
Select, Start, ordinary buttons, sticks, and motion in Astro Bot. The virtual
controller type is a compatibility interface, not proof of the game's full
controller-check or motion-gesture compatibility.
