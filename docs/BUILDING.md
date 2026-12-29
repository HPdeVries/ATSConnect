# Build, first flash and setup

The first flash always goes over USB. After that you can
[update through the web page](FIRMWARE_UPDATES.md).

## 1. Install ESP-IDF

Tested with a 6.1 development version, commit
`ffb63db38b9d59929b6d2600af0f6a11deea13ac`. Other versions may need changes.

```bash
mkdir -p ~/esp && cd ~/esp
git clone https://github.com/espressif/esp-idf.git
cd esp-idf
git checkout ffb63db38b9d59929b6d2600af0f6a11deea13ac
git submodule update --init --recursive
./install.sh esp32c3,esp32s3
```

In every new terminal:

```bash
source ~/esp/esp-idf/export.sh
```

## 2. Create your signing key

Once, from the project folder:

```bash
./tools/gen_signing_key.sh
```

This writes `keys/signing_key.pem`. **Make a backup now** and never share or
commit it. Every image you build is signed with it, and your device only
accepts web updates signed with the same key. Without this file the build
stops.

## 3. Build

Pick your board:

```bash
idf.py set-target esp32c3     # ESP32-C3
idf.py set-target esp32s3     # Waveshare ESP32-S3-ETH
```

Then:

```bash
idf.py build
```

`set-target` clears the build folder and picks the right pins, flash size and
partition table. The signed image is `build/ats_connect.bin`.

## 4. Flash over USB

Find the port (`ls /dev/cu.usbmodem*` on macOS, `ls /dev/ttyACM*` on Linux):

```bash
idf.py -p PORT erase-flash    # new boards only: wipes everything
idf.py -p PORT flash monitor
```

Leave the monitor with Ctrl-]. If the port does not appear or flashing will not
start, hold BOOT, tap RESET, release BOOT and try again.

Without `erase-flash`, a USB flash keeps the stored settings.

## 5. First setup

1. Join the open WiFi network whose name starts with `ATS-Connect-`.
2. Open `http://192.168.4.1/` if the page does not appear by itself.
3. Fill in your WiFi, the panel's 10-digit security password (factory default
   `0123456789`) and a password for the web page. Use a long one.
4. Rejoin your own network and open the link shown on the last page, for
   example `http://ats-connect-a1b2c3.local/`. Log in with **any username** and
   your password.
5. Enter your broker under **Settings → MQTT** and restart.

The setup network is open and unencrypted, so do this at a quiet moment and
finish it in one go. The language choice is stored but does not change anything
yet.

The **Status** page shows the panel connection. The device finds the panel
address (0-3) itself.

## The panel does not answer

A wrong password, a wrong address and a bad cable look exactly the same: the
panel stays silent. Check in this order:

1. CTS, then RX and TX: see [HARDWARE](HARDWARE.md).
2. The panel's computer connection is enabled in its programming.
3. The security password.
4. The address, if you filled one in: clear it to scan again.
5. Nothing else is connected to the panel.

Wait about 20 seconds between attempts. The panel needs that time to let go of
the previous session.

## Start over

Hold BOOT for 10 seconds while the device is running. This erases all settings,
including the web password, and brings back the setup network.
