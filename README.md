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

## SPL compatibility

The SPL build is independent of the installed firmware. SDCR checks the **whole 2 MiB boot partition**, not just the date or the NAND ID. These are SHA-256 prefixes; the release’s `build-info.txt` lists the full hashes.

| FiiO SPL build | Stock | With SDCR shortcut | Supported DISC NAND |
| --- | --- | --- | --- |
| 2025-12-19 | `55653576e5fc` | `89b8c943b1ea` | 20 of 21, excluding `E5B2` |
| 2026-03-27 | `a877bdb11f73` | `589b30c4401b` | All 21, including `E5B2` |
| 2026-07-24 | `3a3c248bacb6` | `eaff1050385e` | All 21, including `E5B2` |

**Install Custom SPL** and the USB installer apply the same 204-byte patch without changing your SPL revision. To remove the shortcut, restore the matching stock backup. Upgrades are allowed; downgrades are blocked. Emergency rescue ships only the July 2026 factory SPL.

**Third-party SPL?** Choose **SDCR only** or **Keep current SPL** over USB. Recovery and MainOS can be installed without replacing a modified bootloader based on any of the three builds. The flasher checks the boot header, checksums, build signature, NAND table, partition layout and erased tail. This doesn't prove that a third-party modification works. It never gives permission to patch or replace it.

**Unknown SPL or NAND?** In SDCR, choose **Backup → SPL → Save backup**. The installer applet also offers **Backup SPL → Save backup** from stock MainOS, without installing SDCR first. A clean physical read saves a verified 2 MiB copy to `backup/SPL/` on the SD card. Neither a backup nor its checksum authorizes a bootloader write.

Please [open an issue](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/new) with the error and, if you’re comfortable sharing them, **only the `.bin` file from `backup/SPL/` and its `.sha256.txt`**. Never upload userdata, calibration data or a full NAND dump.

Thanks to [@puckipedia](https://github.com/puckipedia) for the [March SPL](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/9) and [@cozycircuit-design](https://github.com/cozycircuit-design) for the [July SPL](https://github.com/linuxct/ingenic-x2000-web-flasher/issues/1).

<details>
<summary>Adding support for a new NAND or SPL</summary>

Check both FiiO kernels independently. The build compares their 256 MiB device registrations, geometry and ECC callbacks against the reviewed NAND profiles. A new USB profile also needs verified cache addressing, plane selection and bad-block handling. Kernel support alone never enables a raw USB driver or an SPL write.

Verify a clean stock dump and its ROM checksums, partition layout, READID table, selector entry points and cache widths before adding a revision. Pin both complete images and their first blocks, update the compatibility matrices in both projects, and run `python3 spl/identities.py "$SPL_STOCK_DEC" "$SPL_STOCK_MAR" "$SPL_STOCK"` with the current verified inputs. Test the factory and patched boot paths, interrupted writes, upgrade and downgrade cases in emulation and then on hardware. Never submit the device dump in a commit.

</details>

## Firmware and backups

- **Install** selects a trusted MainOS `.squashfs`. If you already chose firmware in the applet, SDCR starts that install automatically. If it stops, choose **Retry**, **Choose image** or **Restore**.
- **Backup / Restore** uses `backup/MainOS/`, `backup/Recovery/`, `backup/SPL/` and `backup/userdata/`. Keep each file with its `.sha256.txt` companion. Userdata is **not encrypted**.
- **Recovery** in this menu means the filesystem. To restore both the original kernel and filesystem, use **Restore stock** in the installer applet. It looks for the original kernel in `backup/RecoveryKernel/`.
- **Advanced → Set device RTC** sets the clock used for backup names. If the year is before 2025, setup opens automatically. Enter the date and time in **UTC**. **VOL+ / VOL−** change a value, **PLAY** advances or saves, and a short **POWER** press goes back.
- **Reboot** lets you start MainOS or Recovery, enter **Mask ROM (USB)** or **Power off**. For Mask ROM, connect the USB data cable first. You don’t need to hold VOL−. If the flasher reports that NAND protection is off, power down completely and use VOL− instead. Neither Mask ROM nor Power off changes the saved boot target.

## Emergency rescue

**[Open the WebUSB flasher](https://linuxct.github.io/snowsky-disc-custom-recovery/rescue/)** in Chrome on a computer or an Android device with USB host support. Use a data cable and stable power. On Windows, use [Zadig](https://zadig.akeo.ie/) to install **WinUSB** for the Mask ROM device **`A108:EAEF`** only.

1. Power off the DISC. Hold **VOL−**, connect USB, then release VOL−. The screen stays blank in Mask ROM. Disconnect other DISC players.
2. Choose a FiiO firmware and whether to replace MainOS as well as Recovery. Rescue makes no backup. Check **Keep current SPL** to leave the bootloader untouched.
3. Click **Restore via USB** and choose the USB device. **Restoration starts immediately.** Keep the tab open and USB connected until verification finishes.

> By default, rescue restores the **July 2026 factory SPL**. If a requested SPL replacement is unsafe, rescue stops before writing anything. An interrupted SPL needs a recognized partial write and a matching stock kernel. Rescue never writes userdata, the device address or the boot selector. A pending update can still run.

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

Choose **1** for factory SPL and Recovery or **2** to also replace MainOS. **3** and **4** do the same without touching the SPL. Choosing starts the restore. From the command line, use `--restore` with optional `--mainos` and `--keep-spl`. `--verify` checks the package offline without accessing USB.

Both methods check the chip, layout and available space first. They skip marked bad blocks in kernels and filesystems, replace only differing blocks, verify each write and independently check the complete images. SPL block zero cannot be relocated. If the installed factory revision is incompatible with the chip, a full rescue must repair it first.

**After verification**, the DISC restarts normally by default (MainOS unless Recovery is pending). You can choose **Power off** or **Mask ROM** instead, or pass `--after poweroff` or `--after maskrom` to the script. USB can keep the DISC powered after a shutdown request. Unplug it when the flasher says to. If the backlight stays on, hold Power until it turns off.

If the flasher asks for a cold start, power off and use VOL− as described above. If flashing or verification fails, **stop** and save the error. Don't retry blindly.

[AGPL-3.0](LICENSE) · USB rescue uses [discfw](https://github.com/olegantonyan/discfw) and [diskOS](https://github.com/b0hemia/diskos). FiiO firmware is separate from the project license.
