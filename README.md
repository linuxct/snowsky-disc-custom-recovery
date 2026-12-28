<p align="center">
  <img src="assets/icon.svg" width="132" alt="SDCR recovery disc"><br>
  <img src="assets/logo.svg" width="180" alt="SDCR">
</p>
<h1 align="center">Snowsky Disc Custom Recovery</h1>

Install firmware and make or restore backups on the SNOWSKY DISC, even when MainOS won't start.

[Install via USB](https://linuxct.github.io/snowsky-disc-custom-recovery/install/) · [Installer applet](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet) · [Releases](https://github.com/linuxct/snowsky-disc-custom-recovery/releases) · [Emergency rescue](#emergency-rescue)

## Install and open SDCR

Both methods replace the Recovery filesystem and kernel. Neither replaces MainOS or userdata.

### Install over USB

1. Charge the Disc and [open the USB installer](https://linuxct.github.io/snowsky-disc-custom-recovery/install/) in Google Chrome. On Windows, [set up WinUSB](#emergency-rescue) first.
2. Power off the Disc. Hold **VOL−** while connecting a USB data cable, then release **VOL−**. The screen stays blank.
3. Choose **SDCR only** to keep your bootloader, or **SDCR with custom SPL** to open Recovery by holding **PLAY** at power-on. Your browser patches the verified factory SPL from your Disc. **Losing power during a bootloader write can prevent startup.** Have the [rescue kit](#offline-scripts) ready.
4. Click **Install via USB** and select the Disc. This starts installation immediately. Keep USB connected until verification finishes and the Disc restarts.

Use **Download stock backup** to save any recognized originals. The browser stores them locally before flashing, not on the SD card. Clearing site data removes that copy. Extract the ZIP to the card root to use the backups with the applet or SDCR.

Without the SPL shortcut, use **CFW Installer → Reboot to recovery** or your firmware’s recovery option.

### Install from FiiO MainOS

1. Charge the player, then download [disc-custom-firmware-installer.zip](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest/download/disc-custom-firmware-installer.zip) and extract it to the SD card root.
2. In FiiO MainOS, open **CFW Installer → Install SDCR**.
3. Choose **Reboot to recovery**. Use **VOL+ / VOL−** to move and **PLAY** to select.

**Optional:** Choose **Install Custom SPL** to open SDCR by holding **PLAY** during a cold boot. Leave PLAY released for MainOS. This changes the bootloader. **Losing power during this write can prevent startup.** Never flash `custom-spl-patch.bin` directly.

SDCR uses FiiO’s NAND driver for all 21 known 256 MiB variants, including the XT26G02C (`0b12`). The selector patch leaves FiiO’s NAND code intact. The verified factory SPL recognizes 20 of those chips, not `e5b2`. SDCR and USB rescue refuse to write that SPL on `e5b2`. If SDCR needs a fresh NAND ID, reboot into Recovery and try again.

## Firmware and backups

- **Install** selects a trusted MainOS `.squashfs`. If you already chose firmware in the applet, SDCR starts that install automatically. If it stops, choose **Retry**, **Choose image** or **Restore**.
- **Backup / Restore** uses `backup/MainOS/`, `backup/Recovery/`, `backup/SPL/` and `backup/userdata/`. Keep each file with its `.sha256.txt` companion. Userdata is **not encrypted**. Only recognized SPL images are accepted.
- **Recovery** in this menu means the filesystem. To restore both the original kernel and filesystem, use **Restore stock** in the installer applet. It looks for the original kernel in `backup/RecoveryKernel/`.
- **Advanced → Set device RTC** sets the clock used for backup names. If the year is before 2025, setup opens automatically. Enter the date and time in **UTC**. **VOL+ / VOL−** change a value, **PLAY** advances or saves, and a short **POWER** press goes back.

## Emergency rescue

**[Open the WebUSB flasher](https://linuxct.github.io/snowsky-disc-custom-recovery/rescue/)** in Chrome on a computer or an Android device with USB host support. Use a data cable and stable power. On Windows, use [Zadig](https://zadig.akeo.ie/) to install **WinUSB** for the Mask ROM device **`A108:EAEF`** only.

1. Power off the DISC. Hold **VOL−**, connect USB, then release VOL−. The screen stays blank in Mask ROM. Disconnect other DISC players.
2. Choose a FiiO firmware. **SPL and Recovery** keeps your installed OS. **SPL, Recovery and MainOS** also replaces it, without a backup.
3. Click **Restore via USB** and choose the USB device. **Restoration starts immediately.** Keep the tab open and USB connected until verification finishes.

> Experimental. Rescue skips marked bad blocks in each kernel and filesystem, then verifies the complete images. It stops if the map changes, space runs out or required data is unreadable. The SPL cannot be relocated. Unknown layouts, unknown NAND and `e5b2` are unsupported. An interrupted SPL needs a matching stock kernel. Rescue doesn't write userdata, the device address or the boot selector. A pending update can still run.

If you have an unsupported DISC and are comfortable sharing it, please attach **only your original SPL backup** from `backup/SPL/` and its `.sha256.txt` to a [GitHub issue](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/new). Never upload userdata. The flasher doesn't upload your backup.

The installer and rescue pages use the same [Ingenic X2000 Web Flasher](https://github.com/linuxct/ingenic-x2000-web-flasher). The installer accepts only a verified SDCR release and the optional custom SPL. Rescue restores stock firmware.

### Offline scripts

Download [sdcr-rescue.zip](https://linuxct.github.io/snowsky-disc-custom-recovery/rescue/sdcr-rescue.zip) and its [SHA-256](https://linuxct.github.io/snowsky-disc-custom-recovery/rescue/sdcr-rescue.zip.sha256) together. Verify the ZIP, then extract **everything**, including `.build`, to a new folder. Use Python 3.9+ and enter Mask ROM as above. The scripts use the FiiO version in `sources.txt`.

**macOS / Linux**

```sh
python3 -m venv ../sdcr-env
. ../sdcr-env/bin/activate
python3 -m pip install pyusb==1.3.1 libusb-package
sh rescue.sh
```

**Windows (Command Prompt)**

```bat
py -3 -m venv ..\sdcr-env
call ..\sdcr-env\Scripts\activate.bat
python -m pip install pyusb==1.3.1 libusb-package
rescue.cmd
```

Choose **1** to restore SPL and Recovery or **2** to also replace MainOS. The selection starts the restore. To skip the menu, use `--restore` or `--restore --mainos`. `--verify` checks the package offline without accessing USB.

Both methods check available space first, then replace differing blocks as they go. They read back each changed image and write the SPL last, only if needed. **The DISC reboots automatically after verification**, even if everything already matched. If it stays in Mask ROM after verification, power it off and restart it manually. If flashing or verification fails, **stop** and save the error. Don't retry blindly.

[AGPL-3.0](LICENSE) · USB rescue uses [discfw](https://github.com/olegantonyan/discfw) and [diskOS](https://github.com/b0hemia/diskos). FiiO firmware is separate from the project license.
