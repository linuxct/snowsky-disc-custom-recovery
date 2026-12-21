# DISC bootloader and recovery

This repository owns the DISC custom SPL and custom recovery together. The working custom firmware installer applet is a separate project. Keep its current minimal recovery intact until both replacements are hardware-verified and ready for integration. The installer will then consume the tested recovery and SPL from this project, not maintain a second implementation.

## Hardware baseline

On a DISC running the USB RAM prototype from `25af430`, `--boot-auto` reached MAIN with no keys held and REC with PLAY held. Both results were observed on hardware. The existing recovery flag taking priority with PLAY released was verified in the MIPS model only. These tests do not establish cold boot from NAND: USB still loads the DDR initializer and the selector separately. No `mtd0` image was installed.

## Test checkpoints

- Every turn that tests changes, sanitize, verify, commit the tested source and push to `git@github.com:linuxct/snowsky-disc-custom-recovery.git`. Check the destination and report the pushed revision. Do not force-push, publish unrelated edits, or make empty commits for reruns.
- Include reproducible inputs and tests, not device dumps, firmware binaries, SD contents, logs, credentials, personal paths, local environments or build outputs. Record hardware findings without device identifiers. Distinguish hardware observations, model results, and what remains untested.
- For RAM tests, run `make spl-env` once if needed, then `make spl-test`. Set `CROSS` for a non-default MIPS toolchain. Set `SPL_CAPTURE` to a local 2.73 dump directory containing `kernel_main_*.bin` and `kernel_recovery_*.bin` to exercise the real kernels; never commit them.
- Test the FiiO overlay separately with `make factory-test`, using `SPL_CAPTURE` with the two kernels and the matching `boot_*.bin` partition dump. `spl/factory.py DUMP` is an offline dry run. The replay starts after DDR initialization and stops at kernel entry. Do not feed a candidate to Cloner or the USB runner: the full factory SPL exceeds the verified USB window and retains normal `/linuxrc` startup.
- Hardware runs require the verified diskOS DDR bootstrap in the sibling `diskos/flash` checkout. Remove the SD, enter mask ROM with VOL-, release it, then run `.build/spl-env/bin/python spl/run.py --boot-auto`. Set PLAY before running: held selects REC, released selects MAIN. A pending recovery flag takes priority.
- Default to RAM-only diagnostics. Never write `mtd0`, change the persistent `mtd5` flag or start an updater for a selector test. A lost ROM connection is not proof of boot; look for a live screen on the player.
