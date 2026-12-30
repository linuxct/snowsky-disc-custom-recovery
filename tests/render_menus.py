# SPDX-License-Identifier: AGPL-3.0-or-later
"""make recovery-menus: assemble native MIPS framebuffer captures with Pillow."""
from pathlib import Path
import sys

from PIL import Image, ImageDraw, ImageFont


ROWS = [
    ('Navigation', ['home', 'no-sd', 'unmounted', 'unknown-charge', 'custom-spl', 'about']),
    ('Advanced', ['advanced', 'advanced-mount', 'advanced-eject', 'advanced-restore', 'advanced-about', 'advanced-back']),
    ('Device RTC', ['advanced-clock', 'clock-manual', 'clock-skip', 'clock-failed']),
    ('Clock setup', ['clock-year', 'clock-month', 'clock-day', 'clock-hour', 'clock-minute', 'clock-second']),
    ('SD explorer', ['images-first', 'images-middle', 'images-tail', 'images-last', 'images-wrap', 'backup-folders']),
    ('Folders', ['nested', 'folder-up', 'empty-folder', 'folder-return', 'nested-backup']),
    ('Choose an image', ['images', 'no-images', 'no-backups', 'check-failed']),
    ('Install MainOS', ['Checking image', 'install', 'long-confirm', 'install-action', 'Installing', 'Verified']),
    ('Partition selection', ['backup-targets', 'restore-targets']),
    ('Backup', ['backup-prompt', 'backup-action', 'Backing up', 'backup', 'backup-failed']),
    ('Recovery and userdata', ['backup-recovery', 'recovery-saved', 'backup-userdata', 'userdata-saved']),
    ('Restore Recovery', ['recovery-picker', 'recovery-action', 'recovery-done', 'recovery-retry']),
    ('Restore userdata', ['userdata-picker', 'userdata-action', 'userdata-retry', 'backup-parent']),
    ('Restore custom SPL', ['spl-picker', 'custom-action']),
    ('SPL backup', ['backup-spl', 'stock-saved', 'custom-saved', 'unknown-saved']),
    ('Restore MainOS', ['backups', 'backups-next', 'restore', 'restore-action', 'Restoring', 'Restored']),
    ('Custom SPL', ['Checking SPL', 'spl-info', 'spl-continue', 'custom-present']),
    ('Install Custom SPL', ['spl', 'spl-action', 'Writing SPL', 'spl-installed']),
    ('Restore stock SPL', ['stock-prompt', 'stock-action', 'stock-restored', 'stock-present', 'spl-failed']),
    ('Stopped before erase', ['install-stopped', 'untouched', 'boot-mainos', 'cancel-prompt', 'cancel-action']),
    ('MainOS incomplete', ['interrupted', 'failed', 'keep-sd', 'choose-image', 'failed-restore']),
    ('Previous MainOS', ['rollback', 'rollback-action', 'no-rollback']),
    ('SD card and missing files', ['mount', 'mount-error', 'eject', 'busy', 'log-missing', 'log-empty']),
    ('Recovery log', ['log', 'log-entry', 'log-last', 'log-middle', 'log-first', 'log-back']),
    ('Reboot', ['reboot', 'reboot-recovery', 'Boot target', 'Booting MainOS', 'Booting Recovery', 'reboot-failed']),
    ('USB and power', ['reboot-usb', 'Entering Mask ROM', 'usb-failed', 'power-off', 'Powering off', 'power-failed']),
    ('Safety checks', ['startup', 'buttons', 'locked', 'unknown-spl', 'spl-check', 'unsafe']),
]


def render(build):
    size = 360
    heading = ImageFont.truetype(str(build / 'nunito/Nunito-750.ttf'), 42)
    title = ImageFont.truetype(str(build / 'nunito/Nunito-750.ttf'), 29)
    body = ImageFont.truetype(str(build / 'nunito/Nunito-550.ttf'), 23)
    mask = Image.new('L', (size * 4, size * 4))
    ImageDraw.Draw(mask).ellipse((0, 0, mask.width - 1, mask.height - 1), fill=255)
    mask = mask.resize((size, size), Image.Resampling.LANCZOS)
    width = 2460
    sheet = Image.new('RGB', (width, 154 + len(ROWS) * 464), '#121b29')
    draw = ImageDraw.Draw(sheet)
    draw.text((50, 36), 'SDCR — Snowsky Disc Custom Recovery   /   Menu review', '#f3f6fc', heading)
    draw.text((width - 50, 66), '360 × 360 px    ·    MIPS LVGL    ·    Sample files, battery and log data',
              '#b1bdcc', body, anchor='rm')
    count = 0
    for number, (section, names) in enumerate(ROWS, 1):
        y = 128 + (number - 1) * 464
        draw.line((50, y, width - 50, y), fill='#324355', width=2)
        draw.text((50, y + 15), f'{number:02}', '#43f4b0', title)
        draw.text((108, y + 15), section, '#f3f6fc', title)
        for column, name in enumerate(names):
            raw = name == 'buttons'
            path = build / (name + ('.raw' if raw else '.bgra'))
            panel = Image.frombytes('RGBA', (size, size), path.read_bytes(), 'raw', 'BGRA').convert('RGB')
            if raw:
                panel = panel.transpose(Image.Transpose.ROTATE_180)
            x = (width - 400 * len(names)) // 2 + column * 400 + 20
            sheet.paste(panel, (x, y + 72), mask)
            count += 1
    output = build / 'recovery-menus.png'
    sheet.save(output)
    print(f'{output}: {count} screens, {width} x {sheet.height}')


if __name__ == '__main__':
    render(Path(sys.argv[1]))
