# Firmware update from SD card

1. Create a `/firmware` directory on the SD card and copy the application
   binary to `/firmware/firmware.bin`.
2. Insert the card and power on or reboot the device.
3. The device mounts the card, installs the image using the ESP32 OTA update
   library, and reboots. No network or serial command is required.
4. On boot, the newly installed firmware renames the image to
   `/firmware/firmware.<TYPE>.<version>`, for example
   `/firmware/firmware.TANGO.v2.0.0-beta.05`.

Use the application binary, not a merged flash image. The updater does not
check the firmware type or version; the ESP32 update library performs its
normal image and partition checks. Upgrades, downgrades, and reflashing the
same version are allowed. A same-name archive is replaced.

The updater stages the file as `/firmware/firmware.pending.<OTA partition>` before
activating the new image. This prevents an update loop even if the new image
is older and does not implement the archive naming step. In that case, or
if power is lost between staging and activation, the pending file can remain
on the card. Rename it to `/firmware/firmware.bin` to explicitly retry.

Read/write or image errors leave the existing firmware bootable, with the
input file retained (under its pending name if restoring it fails). A normal
boot with no `/firmware/firmware.bin` does not flash anything.

An available SD card is mounted automatically. `recordToSdCard` controls
whether audio is recorded directly to SD or PSRAM; it does not disable SD
logs or firmware updates. If SD mounting fails, the existing PSRAM fallback
and storage recovery mechanisms remain in use. Legacy `useSdCard` / `usc`
configuration values are ignored. Existing SD bus and format-on-failure
settings are unchanged.
