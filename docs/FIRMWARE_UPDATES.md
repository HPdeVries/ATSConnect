# Updating and signing

The device never looks for updates itself. You build an image and upload it.

## Update through the web page

1. Raise the number in `version.txt`.
2. Build for the right board: `idf.py build`.
3. Open **Firmware** in the web interface and upload
   **`build/ats_connect.bin`**.

The device checks the signature, restarts and runs the new version. If that
version does not start properly, it goes back to the previous one. A rejected
upload changes nothing.

Your settings stay. Older versions are accepted too, so you can go back.

## How signing works

`idf.py build` signs the image with `keys/signing_key.pem`. The device
compares the signature with the key **of the firmware it is running now**. So:

| Situation | What to do |
|---|---|
| Same key | Upload through the web page |
| Different key, or key lost | Flash once over USB with the new key |
| First flash of a board | USB; it accepts any key |
| Building on another computer | Copy your key there first, safely |

Check an image yourself:

```bash
espsecure verify-signature --version 2 --keyfile keys/signing_key.pem build/ats_connect.bin
```

### What signing does not do

This is **not** Secure Boot. It stops a wrong or foreign image from being
uploaded over the network. It does not stop someone with the board in hand:
they can flash anything over USB and read the stored passwords.

ESP-IDF also offers Secure Boot and flash encryption. They burn fuses in the
chip and cannot be undone; a mistake or lost key can make the board unusable.
This project does not enable them and has not been tested with them.

## Upload refused

| Cause | Fix |
|---|---|
| Built with another key | Use the original key, or flash over USB |
| Built for the other board | `idf.py set-target ...`, build again |
| Wrong file | Use `build/ats_connect.bin`, not the `-unsigned` file, bootloader or a merged image |
| Changed partition table | Flash over USB; an upload only replaces the app |
