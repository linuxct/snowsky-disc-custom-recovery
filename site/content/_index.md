+++
title = "Snowsky Disc Custom Recovery project (SDCR)"
author = "linuxct"
+++

## Introduction {#intro}

I've been working on a recovery mechanism that runs independently from the operating system/firmware installed on your Disc's. The way it works is that it replaces the kernel2 and rootfs2 (mtd3 and mtd4) with a custom recovery implementation that resembles those from Android, like CWM and TWRP. 

The recovery is able to run independently from the installed OS (MainOS/mtd1 and mtd2) because it adds a button hook into the device's SPL, **allowing you to get back into the recovery just by pressing the Play/Pause button while restarting the Disc**, **even if all goes wrong on the installed OS on the Disc**.

**Note:** Installing the SPL patch is entirely optional. Without it, you can still access recovery through the Custom Firmware Installer applet or any other mechanism that instructs the Disc to reboot into recovery.

## Why? / What problems does it intend to solve? {#why}

With more and more people working on custom firmware for the Disc, I wanted to make sure that there existed a "common" mechanism through which it's possible to install, switch between and recover from different firmwares.

For example, imagine the following scenarios:

* You installed a firmware that, despite flashing correctly onto the device, doesn't boot or gets stuck in a bootloop.
* You want to try out a different firmware but retain the ability to go back to your previous installation, including your settings and user data.
* You're developing your own firmware and want to quickly test different builds without having to hook up your Disc to a computer every time something goes wrong.
* You relied on the Custom Firmware Installer applet to install a custom firmware, but the new firmware doesn't support FiiO's third-party applets anymore. How do you install another firmware, or go back to stock?

All of these would only be possible through a computer, and having the necessary tools, drivers and skills to restore your Disc back to your desired state. The idea is that **all these situations can be solved** **directly from the Disc itself, with nothing but an SD card**.

Additionally, in an idyllic world where CFW developers get on this same boat and start distributing their firmwares as .squashfs archives, they would not need to implement their own firmware flashing mechanisms or require their users to rely on a computer to install them on the first place; instead they simply provide an option to reboot into recovery and let SDCR handle the rest.

## What can it do? {#features}

* **Install**: Browse your SD card and install compatible MainOS .squashfs firmware images.
* **Backup**: Create backups of MainOS, Recovery, SPL and Userdata directly onto your SD card.
* **Restore**: Restore previously created backups, including your user data. Additional restrictions apply to bootloader images to prevent flashing arbitrary SPLs.
* **Install Custom SPL**: Install the optional bootloader patch that allows you to enter recovery by holding Play/Pause during startup.
* **Advanced**: View recovery logs, mount and safely-eject the SD card, adjust the device's real-time clock and restore the original SPL.
* **Reboot**: Start MainOS or Recovery, enter Mask ROM over USB, or power off.

All backups are stored under the `backup/` directory on your SD card, organized by partition and timestamp, alongside their respective SHA-256 checksums.

With the help of discfw's developer, [u/oleg_antonyan](https://www.reddit.com/user/oleg_antonyan/), I have tried to ensure that the flashing process is as safe as possible, including checking for NAND bad blocks, verifying writes block by block and verifying the resulting image against its SHA-256 checksum. If a firmware install fails midway, the recovery allows you to retry, restore a backup you already had, or swap to another firmware, in case the image you were trying to install is the fault.

## What if all goes wrong? Emergency rescue {#rescue}

If the Disc won't boot, **[open the USB flasher](rescue/)** in Chrome on a computer or an Android device with USB host support. On Windows, [set up WinUSB](https://github.com/linuxct/snowsky-disc-custom-recovery#emergency-rescue) first.

**Prefer offline scripts?** Download the [rescue ZIP](rescue/sdcr-rescue.zip) and [SHA-256](rescue/sdcr-rescue.zip.sha256), then follow the [Windows, macOS or Linux instructions](https://github.com/linuxct/snowsky-disc-custom-recovery#offline-scripts).

Choose **Recovery** to keep your installed MainOS or **Recovery and MainOS** to replace it without a backup. Both restore stock Recovery (kernel and filesystem).

By default, rescue also restores FiiO's **July 2026 SPL**. This upgrades the December 2025 and March 2026 bootloaders even if you choose older firmware. Select **Keep current SPL** to leave the bootloader untouched with either choice. Use this option for a third-party SPL. If the selected operation isn't supported, rescue stops rather than changing your selection.

Click **Restore via USB** and select the Disc to start. Keep USB connected until verification finishes. By default the Disc reboots automatically, even if everything already matched. Under **After flashing (optional)** you can instead choose to power off or restart in Mask ROM. Rescue leaves userdata and the boot selector alone, so a pending update can still run.

Rescue checks available space, skips marked bad blocks and replaces only differing blocks. It double-checks corrected reads, verifies each write and checks the complete images before rebooting. If flashing or verification fails, the Disc won't reboot automatically. Stop and save the error.

The USB flasher, the selected kernels and the bootloader must each [support your NAND chip](https://github.com/linuxct/snowsky-disc-custom-recovery#spl-compatibility). Support for one doesn't imply support for the others.

**Third-party SPL?** You can install MainOS or Recovery without writing the SPL if the installed bootloader passes the checks for a compatible December 2025, March 2026 or July 2026 variant. Choose **SDCR only** in the USB installer or **Keep current SPL** in rescue. SDCR won't patch or replace a third-party SPL.

**Unknown NAND chip?** If FiiO MainOS still boots, use **Backup SPL** in [Disc CFW Installer](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest) v0.6.0 or later. Please [open an issue](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/new) with the reported chip ID and, if you're comfortable sharing it, the SPL backup and its checksum. Don't upload userdata or a full NAND dump.

**Unknown SPL?** In SDCR v0.2.1 or later, choose **Backup → SPL → Save backup**. If the full bootloader reads cleanly, SDCR saves a copy to the SD card. It won't patch or replace an unknown SPL, or restore an unknown backup.

If you're comfortable sharing it, please attach only the `.bin` file from `backup/SPL/` and its `.sha256.txt` to a [GitHub issue](https://github.com/linuxct/snowsky-disc-custom-recovery/issues/new). Please don't upload userdata or a full NAND dump.

## How to install it {#install}

You can [install SDCR over USB](install/) from Chrome, even if your firmware doesn't support FiiO applets. If you're running FiiO's firmware, you can also use my Custom Firmware Installer applet without a computer.

> **SDCR is still in testing.** I vibecoded this project, and it can write to some rather sensitive parts of your Disc, including Recovery and the bootloader. Installing the recovery itself should be safe, but a wrong modification to the SPL can render your device unbootable (normally, only if something goes wrong). If you wish to install the custom SPL, please have the [emergency rescue package](https://github.com/linuxct/snowsky-disc-custom-recovery#emergency-rescue) downloaded, verified and extracted on a computer nearby.

I've tested SDCR extensively on my own Disc, but I haven't been able to test every NAND variant. If you're up for trying it, I'd really appreciate it if you could [report any issues on GitHub](https://github.com/linuxct/snowsky-disc-custom-recovery/issues). If SDCR refuses an operation on your hardware, please let me know rather than trying to bypass the check.

### Install over USB {#usb-install}

1. Charge the Disc and [open the USB installer](install/) in Chrome. Follow the instructions to enter Mask ROM.
2. Choose **SDCR only** to keep your bootloader, or **SDCR with custom SPL** to open Recovery by holding **PLAY** at power-on. Your browser applies the patch to the verified original SPL. Neither option replaces MainOS.
3. Click **Install via USB** and select the Disc. Installation starts immediately. Keep it connected until verification finishes and the Disc restarts.

Use **Download stock backup** to keep a copy of any original files the installer recognized. Unlike the applet, the browser can't write to the SD card. Extract the ZIP to the card's root if you want to restore those files later.

### Install from FiiO MainOS {#applet-install}

1. Download the latest Custom Firmware Installer: [disc-custom-firmware-installer.zip](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest/download/disc-custom-firmware-installer.zip)
2. Extract its contents to the root of your SD card, replacing the previous version of the applet if you have it installed.
3. Make sure your Disc has over 40% battery or is connected to USB power.
4. Open "**Disc CFW Installer**" from FiiO's operating system.
5. Select "**Install SDCR**" and confirm the installation.
6. Once installed, select **Reboot to recovery**.

That's it! You now have a custom recovery installed, without having modified MainOS or the bootloader. The installer also backs up the stock FiiO recovery partitions, allowing you to restore them later using the **Restore stock** option.

### Optional: Installing the custom SPL {#custom-spl}

> **Before modifying the SPL**, have a computer nearby with the [emergency rescue package](https://github.com/linuxct/snowsky-disc-custom-recovery#emergency-rescue) already downloaded, verified and extracted, in case you need it.

If you chose **SDCR with custom SPL** in the [USB installer](install/), the patch is already installed. Otherwise, you can patch a [supported factory SPL](https://github.com/linuxct/snowsky-disc-custom-recovery#spl-compatibility) directly on your Disc. The March 27, 2026 SPL requires SDCR v0.3.0 or later.

To add the shortcut from SDCR:

1. Boot into SDCR.
2. Select **Install Custom SPL**.
3. Read the explanation, select **Continue** and confirm the installation.
4. Wait for the bootloader to be written and verified.

From this point onwards:

* **Power on normally**: Boot into your installed firmware.
* **Hold Play/Pause while powering on**: Boot into SDCR.

The custom SPL is a small patch to FiiO's original bootloader. It keeps the installed revision, hardware initialization and NAND driver. To remove the shortcut, use **Advanced → Restore stock SPL** with the matching original backup. You can upgrade to a newer SPL, but you can't downgrade.

> **Please be aware that losing power while writing the bootloader can prevent the Disc from starting up normally.** Do not interrupt this process.

## Downloads and source code {#downloads}

- [Snowsky Disc Custom Recovery](https://github.com/linuxct/snowsky-disc-custom-recovery/releases/latest)
- [Custom Firmware Installer](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet/releases/latest)
- [SDCR source code](https://github.com/linuxct/snowsky-disc-custom-recovery)
- [Custom Firmware Installer source code](https://github.com/linuxct/snowsky-disc-custom-firmware-installer-applet)

Both projects are open source and licensed under AGPL-3.0.

## Special thanks {#thanks}

Special thanks to [u/oleg_antonyan](https://www.reddit.com/user/oleg_antonyan/) for their advice on supporting the different NAND chips used in the Disc, handling bad blocks and writing to NAND safely.

I'd also like to thank [u/oleg_antonyan](https://www.reddit.com/user/oleg_antonyan/) and [u/partlypoetic_](https://www.reddit.com/user/partlypoetic_/) for sharing their open source work on [discfw](https://github.com/olegantonyan/discfw) and [diskOS](https://github.com/b0hemia/diskos). Without their contributions, SDCR wouldn't have been possible.
