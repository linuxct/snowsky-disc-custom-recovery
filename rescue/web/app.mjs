// SPDX-License-Identifier: AGPL-3.0-or-later
import {createStockRescue, createRecoveryInstall, isSupported} from './index.mjs';
import {catalog} from './catalog.mjs';

const panel = document.querySelector('#disc-rescue');
const field = id => panel.querySelector(`#${id}`);
const operation = panel.dataset.operation;
const install = operation === 'install';
const firmware = field('firmware'), scope = field('scope'), extra = field(install ? 'spl' : 'mainos');
const action = field('rescue-action'), size = field('rescue-size');
const status = field('rescue-status'), meter = field('rescue-progress'), report = field('rescue-report');
const supported = isSupported() && navigator.userAgentData?.brands?.some(({brand}) => brand === 'Google Chrome');
let versions, backup;

function progress({message, current, total}) {
    meter.hidden = !total;
    if (total) {
        meter.max = total;
        meter.value = current;
        message += ` · ${Math.floor(current / total * 100)}%`;
    }
    status.textContent = message;
}

function plans({tag, recovery, firmware, images}) {
    if (install) return {
        tag, label: `${tag} · Based on FiiO ${firmware}`,
        standard: createRecoveryInstall({images, includeSPL: false}),
        extended: createRecoveryInstall({images, includeSPL: true}),
    };
    return {
        tag, label: `FiiO ${tag} · Recovery v${recovery}`,
        standard: createStockRescue({images, includeMainOS: false}),
        extended: createStockRescue({images, includeMainOS: true}),
    };
}

function selected() {
    const version = versions[firmware.selectedIndex];
    return extra.checked ? version.extended : version.standard;
}

function instruction() {
    if (!supported) return install ? 'Open this page directly in Google Chrome with WebUSB enabled.' :
        'Open this page directly in Chrome with WebUSB, or use the offline rescue kit.';
    if (!install) return 'Selecting the Disc starts the restore. Keep it connected until it reboots.';
    return extra.checked ? 'Keep the Disc connected. If the bootloader update is interrupted, the Disc may not boot.' :
        'This replaces Recovery, not MainOS. Keep the Disc connected until it restarts.';
}

function select() {
    size.textContent = `${(selected().downloadBytes / 1048576).toFixed(1)} MiB`;
    firmware.disabled = versions.length === 1;
    scope.disabled = action.disabled = false;
    progress({message: instruction()});
}

function offerBackup(file) {
    if (!file) return;
    const link = field('stock-backup');
    if (link.href) URL.revokeObjectURL(link.href);
    link.href = URL.createObjectURL(file);
    link.download = file.name;
    link.hidden = false;
}

async function preserve(parts) {
    try {
        offerBackup(await backup.saveBackup(parts));
    } catch (error) {
        throw new Error(`Could not save the stock backup in this browser: ${error.message}`);
    }
}

function success(result, job) {
    if (!install) return result.writtenBlocks ? 'Restore verified. Reboot requested.' :
        'Everything already matched. Nothing was written. Reboot requested.';
    const next = job.targets.includes('spl') ? 'Hold PLAY when powering on to open SDCR.' :
        'In CFW Installer, choose Reboot to recovery to open SDCR.';
    return `${result.writtenBlocks ? 'SDCR installed and verified.' : 'SDCR already matched. Nothing was written.'} Reboot requested. ${next}`;
}

async function run() {
    if (action.disabled) return;
    const job = selected();
    firmware.disabled = scope.disabled = action.disabled = true;
    progress({message: install ? 'Choose the X2000 USB device to start installation.' : 'Select the X2000 USB device.'});
    try {
        const callbacks = {onProgress: progress, onReport: text => { report.textContent = text; }};
        if (install) callbacks.onBackup = preserve;
        const result = await job.flash(callbacks);
        progress({message: success(result, job)});
    } catch (error) {
        if (error.cancelled) {
            select();
            progress({message: `No Disc selected. Nothing was written. ${install ? instruction() : 'Select the Disc to start restoring.'}`});
            return;
        }
        status.classList.add('danger');
        const task = install ? 'Installation' : 'Restore';
        progress({message: error.verified ?
            `${task} verified. Reboot not confirmed: ${error.message} If the Disc stays in Mask ROM, restart it manually.` :
            `${task} stopped. ${error.message} ${error.mayHaveWritten ? 'The write may be incomplete. Keep USB connected. Do not retry blindly.' : 'No NAND writes.'}`});
    }
}

if (!supported) {
    // Native disabled buttons swallow clicks and keyboard activation.
    action.setAttribute('aria-disabled', 'true');
    action.disabled = false;
    action.addEventListener('click', () => {
        window.alert(`This browser is not supported. Switch to Google Chrome with WebUSB enabled to ${install ? 'install SDCR' : 'restore your Disc'}.`);
    });
}

try {
    if (install && supported) {
        backup = await import('./backup.mjs');
        offerBackup(await backup.latestBackup());
    }
    versions = (await catalog(import.meta.url, operation)).map(plans);
    firmware.replaceChildren(...versions.map(v => new Option(v.label, v.tag)));
    firmware.selectedIndex = 0;
    field('recovery').checked = true;
    if (supported) action.addEventListener('click', run);
    scope.addEventListener('change', select);
    firmware.addEventListener('change', select);
    select();
} catch (error) {
    firmware.replaceChildren(new Option(install ? 'SDCR unavailable' : 'Firmware unavailable'));
    status.classList.add('danger');
    progress({message: install ? 'Could not prepare the installer. Reload this page or use the CFW Installer applet.' :
        'Reload the page or use the offline kit.'});
    report.textContent = error.message;
} finally {
    panel.removeAttribute('data-loading');
}
