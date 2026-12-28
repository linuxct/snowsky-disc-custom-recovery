// SPDX-License-Identifier: AGPL-3.0-or-later
import {catalog, downloadSize, prepare} from './kit.mjs';
import {WebRom} from './usb.mjs';
import {Rescue} from './restore.mjs';

const panel = document.querySelector('#disc-rescue');
const field = id => panel.querySelector(`#${id}`);
const firmware = field('firmware'), scope = field('scope'), mainos = field('mainos');
const action = field('rescue-action'), size = field('rescue-size');
const status = field('rescue-status'), meter = field('rescue-progress');
const supported = Boolean(window.isSecureContext && navigator.usb && window.top === window);
let versions;

function progress(message, current, total) {
    meter.hidden = !total;
    if (total) {
        meter.max = total;
        meter.value = current;
        message += ` · ${Math.floor(current / total * 100)}%`;
    }
    status.textContent = message;
}

function select() {
    const version = versions[firmware.selectedIndex];
    size.textContent = `${(downloadSize(version, mainos.checked) / 1048576).toFixed(1)} MiB`;
    firmware.disabled = scope.disabled = false;
    action.disabled = !supported;
    action.textContent = mainos.checked ? 'Restore and replace MainOS' : 'Restore via USB';
    progress(supported ? 'Selecting the Disc starts the restore. Keep it connected until it reboots.' :
        'Open this page directly in Chrome with WebUSB, or use the offline rescue kit.');
}

function guard(event) {
    event.preventDefault();
    event.returnValue = true;
}

async function run() {
    if (action.disabled) return;
    const version = versions[firmware.selectedIndex], full = mainos.checked;
    firmware.disabled = scope.disabled = action.disabled = true;
    action.textContent = 'Connecting…';
    progress('Select the X2000 USB device.');
    let rom, session, wake;
    try {
        // requestDevice must run in the click activation. No NAND access until
        // every selected firmware file and probe has been verified locally.
        rom = await WebRom.open();
        window.addEventListener('beforeunload', guard);
        wake = await navigator.wakeLock?.request('screen').catch(() => null);
        action.textContent = `Restoring FiiO ${version.tag}…`;
        progress('Downloading and verifying firmware…');
        const kit = await prepare(version, full, progress, rom.signal);
        session = new Rescue(rom, kit, progress);
        const changed = await session.restore(summary => { field('rescue-report').textContent = summary; });
        action.textContent = 'Verified';
        progress(changed ? 'Restore complete. Reboot requested.' :
            'Everything already matched. Nothing was written. Reboot requested.');
    } catch (error) {
        if (session?.verified) {
            action.textContent = 'Verified';
            status.classList.add('danger');
            progress(`Reboot not confirmed: ${error.message} If the Disc stays in Mask ROM, restart it manually.`);
        } else if (!rom && error.name === 'NotFoundError') {
            select();
            progress('No Disc selected. Nothing was written. Select the Disc to start restoring.');
        } else {
            action.textContent = 'Stopped';
            status.classList.add('danger');
            progress(`${error.message} ${session?.mayHaveWritten ? 'Restoration incomplete or uncertain. Keep USB connected. Do not retry blindly.' : 'No NAND writes.'}`);
        }
    } finally {
        window.removeEventListener('beforeunload', guard);
        await wake?.release().catch(() => {});
        await rom?.close();
    }
}

action.addEventListener('click', run);
scope.addEventListener('change', select);
firmware.addEventListener('change', select);
try {
    versions = await catalog();
    firmware.replaceChildren(...versions.map(v => new Option(`FiiO ${v.tag} · Recovery v${v.recovery}`, v.tag)));
    firmware.selectedIndex = 0;
    field('recovery').checked = true;
    select();
} catch (error) {
    firmware.replaceChildren(new Option('Firmware unavailable'));
    status.classList.add('danger');
    progress('Reload the page or use the offline kit.');
    field('rescue-report').textContent = error.message;
} finally {
    panel.removeAttribute('data-loading');
}
