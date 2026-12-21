# DISC bootloader and recovery

This repository owns the DISC custom SPL and custom recovery together. The working custom firmware installer applet is a separate project. Keep its current minimal recovery intact until both replacements are hardware-verified and ready for integration. The installer will then consume the tested recovery and SPL from this project, not maintain a second implementation.

## Hardware baseline

On a DISC running the USB RAM prototype from `25af430`, `--boot-auto` reached MAIN with no keys held and REC with PLAY held. Both results were observed on hardware. The existing recovery flag taking priority with PLAY released was verified in the MIPS model only. These tests do not establish cold boot from NAND: USB still loads the DDR initializer and the selector separately. No `mtd0` image was installed.

## Test checkpoints

- Every turn that tests changes, sanitize, verify, commit the tested source and push to `git@github.com:linuxct/snowsky-disc-custom-recovery.git`. Check the destination and report the pushed revision. Do not force-push, publish unrelated edits, or make empty commits for reruns.
- Include reproducible inputs and tests, not device dumps, firmware binaries, SD contents, logs, credentials, personal paths, local environments or build outputs. Record hardware findings without device identifiers. Distinguish hardware observations, model results, and what remains untested.
- For RAM tests, run `make spl-env` once if needed, then `make spl-test`. Set `CROSS` for a non-default MIPS toolchain. Set `SPL_CAPTURE` to a local 2.73 dump directory containing `kernel_main_*.bin` and `kernel_recovery_*.bin` to exercise the real kernels; never commit them.
- Test the FiiO overlay separately with `make factory-test`, using `SPL_CAPTURE` with both kernels and the matching `boot_*.bin`. `spl/factory.py DUMP` is an offline dry run. Emulation covers the USB entry shim and post-DDR code to kernel entry, not DDR training or ROM NAND boot. Only use the original dump as input. Never flash a USB diagnostic. Candidates before the header CRC fix are invalid.
- Remove the SD, enter mask ROM with VOL-, release it, then run `.build/spl-env/bin/python spl/run.py --boot-factory STOCK_DUMP` with PLAY released (MAIN) or held (REC). A pending recovery flag takes priority. `--factory-baseline STOCK_DUMP` uses the stock selector. Each test needs fresh ROM entry. Both use FiiO initialization and a display-only handoff. The older `--boot-auto` prototype instead uses the sibling diskOS DDR stage.
- For an offline rescue kit use `spl/stock.py STOCK_DUMP --prepare DISC_CFG --output NEW_DIRECTORY` with the reviewed X2000 LPDDR3 Cloner config. Keep it private. Only the matching device with known-good physical block zero is eligible. `spl/stock.py READBACK` verifies an independent full mtd0 read against stock. Generated profiles are not proof of hardware restore.
- Default to RAM-only diagnostics. Never write `mtd0`, change the persistent `mtd5` flag or start an updater for a selector test. A lost ROM connection is not proof of boot; look for a live screen on the player.
