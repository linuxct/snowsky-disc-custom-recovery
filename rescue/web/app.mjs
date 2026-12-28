// SPDX-License-Identifier: AGPL-3.0-or-later
import {createStockRescue, isSupported} from './index.mjs';
import {catalog} from './catalog.mjs';

const panel = document.querySelector('#disc-rescue');
const field = id => panel.querySelector(`#${id}`);
const firmware = field('firmware'), scope = field('scope'), mainos = field('mainos');
const action = field('rescue-action'), size = field('rescue-size');
const status = field('rescue-status'), meter = field('rescue-progress');
const canRestore = isSupported() && navigator.userAgentData?.brands?.some(({brand}) => brand === 'Google Chrome');
let versions;

function progress({message, current, total}) {
    meter.hidden = !total;
    if (total) {
        meter.max = total;
        meter.value = current;
        message += ` · ${Math.floor(current / total * 100)}%`;
    }
    status.textContent = message;
}

function selected() {
    const version = versions[firmware.selectedIndex];
    return mainos.checked ? version.full : version.repair;
}

function select() {
    size.textContent = `${(selected().downloadBytes / 1048576).toFixed(1)} MiB`;
    firmware.disabled = scope.disabled = action.disabled = false;
    progress({message: canRestore ? 'Selecting the Disc starts the restore. Keep it connected until it reboots.' :
        'Open this page directly in Chrome with WebUSB, or use the offline rescue kit.'});
}

async function run() {
    if (action.disabled) return;
    const job = selected();
    firmware.disabled = scope.disabled = action.disabled = true;
    progress({message: 'Select the X2000 USB device.'});
    try {
        const result = await job.flash({onProgress: progress, onReport: text => { field('rescue-report').textContent = text; }});
        progress({message: result.writtenBlocks ? 'Restore verified. Reboot requested.' :
            'Everything already matched. Nothing was written. Reboot requested.'});
    } catch (error) {
        if (error.cancelled) {
            select();
            progress({message: 'No Disc selected. Nothing was written. Select the Disc to start restoring.'});
            return;
        }
        status.classList.add('danger');
        progress({message: error.verified ?
            `Restore verified. Reboot not confirmed: ${error.message} If the Disc stays in Mask ROM, restart it manually.` :
            `Restore stopped. ${error.message} ${error.mayHaveWritten ? 'Restoration incomplete or uncertain. Keep USB connected. Do not retry blindly.' : 'No NAND writes.'}`});
    }
}

if (!canRestore) {
    // Native disabled buttons swallow clicks and keyboard activation.
    action.setAttribute('aria-disabled', 'true');
    action.disabled = false;
    action.addEventListener('click', () => {
        window.alert('This browser is not supported. Switch to Google Chrome with WebUSB enabled to restore your Disc.');
    });
}

try {
    versions = (await catalog(import.meta.url)).map(({tag, recovery, images}) => ({tag, recovery,
        repair: createStockRescue({images, includeMainOS: false}),
        full: createStockRescue({images, includeMainOS: true})}));
    firmware.replaceChildren(...versions.map(v => new Option(`FiiO ${v.tag} · Recovery v${v.recovery}`, v.tag)));
    firmware.selectedIndex = 0;
    field('recovery').checked = true;
    if (canRestore) action.addEventListener('click', run);
    scope.addEventListener('change', select);
    firmware.addEventListener('change', select);
    select();
} catch (error) {
    firmware.replaceChildren(new Option('Firmware unavailable'));
    status.classList.add('danger');
    progress({message: 'Reload the page or use the offline kit.'});
    field('rescue-report').textContent = error.message;
} finally {
    panel.removeAttribute('data-loading');
}
