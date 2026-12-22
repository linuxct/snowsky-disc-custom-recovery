<p align="center">
  <img src="assets/icon.svg" width="132" alt="SDCR recovery disc"><br>
  <img src="assets/logo.svg" width="180" alt="SDCR">
</p>
<h1 align="center">Snowsky Disc Custom Recovery</h1>

Install firmware and make or restore backups on the SNOWSKY DISC, even when MainOS won't start.

[Installer applet](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet) · [Releases](https://github.com/linuxct/snowsky-disc-custom-recovery/releases) · [Emergency rescue](#emergency-rescue)

## Install and open SDCR

1. Charge the player, then download [disc-custom-firmware-installer.zip](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest/download/disc-custom-firmware-installer.zip) and extract it to the SD card root.
2. In FiiO MainOS, open **CFW Installer → Install SDCR**. This replaces the Recovery filesystem and kernel, not MainOS. The only change inside Linux is the startup image.
3. Choose **Reboot to recovery**. Use **VOL+ / VOL−** to move and **PLAY** to select.

**Optional:** Choose **Install Custom SPL** to open SDCR by holding **PLAY** during a cold boot. Leave PLAY released for MainOS. This changes the bootloader. **Losing power during this write can prevent startup.** Never flash `custom-spl-patch.bin` directly.

SDCR uses FiiO’s NAND driver for all 21 known 256 MiB variants, including the XT26G02C (`0b12`). The selector patch leaves FiiO’s NAND code intact. The verified factory SPL recognizes 20 of those chips, not `e5b2`. SDCR and USB rescue refuse to write that SPL on `e5b2`. If SDCR needs a fresh NAND ID, reboot into Recovery and try again.

## Firmware and backups

- **Install** selects a trusted MainOS `.squashfs`. If you already chose firmware in the applet, SDCR starts that install automatically. If it stops, choose **Retry**, **Choose image** or **Restore**.
- **Backup / Restore** uses `backup/MainOS/`, `backup/Recovery/`, `backup/SPL/` and `backup/userdata/`. Keep each file with its `.sha256.txt` companion. Userdata is **not encrypted**. Only recognized SPL images are accepted.
- **Recovery** in this menu means the filesystem. To restore both the original kernel and filesystem, use **Restore stock** in the installer applet. It looks for the original kernel in `backup/RecoveryKernel/`.
- **Advanced → Set device RTC** sets the clock used for backup names. If the year is before 2025, setup opens automatically. Enter the date and time in **UTC**. **VOL+ / VOL−** change a value, **PLAY** advances or saves, and a short **POWER** press goes back.

## Emergency rescue

Use a computer if the DISC won't boot after a bootloader or Recovery write. **This restores the factory SPL, Recovery kernel and Recovery filesystem only.** It does not repair MainOS, erase userdata or clear a pending update.

> Experimental. Only `c892` has been tested on hardware. Unknown chips, unrecognized boot images or bad blocks stop the restore. Don't bypass these checks.

1. Download **`sdcr-rescue.zip`** and **`sdcr-rescue.zip.sha256`** together from the [installer release](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases) or [SDCR release](https://github.com/linuxct/snowsky-disc-custom-recovery/releases). Compare the ZIP's SHA-256 with the published checksum. Extract the **whole** ZIP, including `.build`, to a new folder.
2. Power off, hold **VOL−**, connect a USB data cable to the computer, then release VOL−. The screen stays dark in mask ROM. Disconnect other DISC players.
3. With Python 3.9+ installed, open a terminal in the extracted folder. Run the commands for your system. The first run without options inspects the player **without writing**.

**macOS / Linux**

```sh
python3 -m venv ../sdcr-env
. ../sdcr-env/bin/activate
python3 -m pip install pyusb==1.3.1 libusb-package
sh rescue.sh
```

**Windows (Command Prompt)** — Use [Zadig](https://zadig.akeo.ie/) to install **WinUSB** for the mask-ROM device **`A108:EAEF`** only.

```bat
py -3 -m venv ..\sdcr-env
call ..\sdcr-env\Scripts\activate.bat
python -m pip install pyusb==1.3.1 libusb-package
rescue.cmd
```

**Restore:** If inspection passes and repairs are needed, power off and enter mask ROM again. Run **`sh rescue.sh --restore`** or **`rescue.cmd --restore`**. Type `RESTORE DISC` and hold **PLAY** when prompted. Release and hold again if asked to restore the SPL.

Keep USB connected until all three images verify. If verification fails, **stop** and save the terminal output. On success, power off and restart. If Recovery was pending, FiiO's updater may still start.

[AGPL-3.0](LICENSE) · USB rescue uses [discfw](https://github.com/olegantonyan/discfw) and [diskOS](https://github.com/b0hemia/diskos). FiiO firmware is separate from the project license.
