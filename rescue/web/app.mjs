// SPDX-License-Identifier: AGPL-3.0-or-later
import {createStockRescue, createRecoveryInstall, isSupported} from './index.mjs';
import {catalog} from './catalog.mjs';

const panel = document.querySelector('#disc-rescue');
const field = id => panel.querySelector(`#${id}`);
const operation = panel.dataset.operation;
const install = operation === 'install';
const firmware = field('firmware'), scope = field('scope'), extra = field(install ? 'spl' : 'mainos');
const keepSPL = install ? null : field('keep-spl');
const action = field('rescue-action'), size = field('rescue-size');
const afterFlash = field('after-flash');
const requests = {reboot: 'Reboot', poweroff: 'Power off', maskrom: 'Mask ROM restart'};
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
    const create = (extended, keep, afterFlash = 'reboot') => install ?
        createRecoveryInstall({images, includeSPL: extended, afterFlash}) :
        createStockRescue({images, includeMainOS: extended, includeSPL: !keep, afterFlash});
    return {
        tag, label: install ? `${tag} · Based on FiiO ${firmware}` : `FiiO ${tag} · Recovery v${recovery}`,
        create, standard: create(false, false), extended: create(true, false),
        keep: install ? null : create(false, true), keepExtended: install ? null : create(true, true),
    };
}

function selected(finish = 'reboot') {
    const version = versions[firmware.selectedIndex];
    if (finish !== 'reboot') return version.create(extra.checked, keepSPL?.checked, finish);
    if (keepSPL?.checked) return extra.checked ? version.keepExtended : version.keep;
    return extra.checked ? version.extended : version.standard;
}

function instruction() {
    if (!supported) return install ? 'Open this page directly in Google Chrome with WebUSB enabled.' :
        'Open this page directly in Chrome with WebUSB, or use the offline rescue kit.';
    if (!install) return keepSPL.checked ?
        'Selecting the Disc starts the restore without writing the SPL. Keep USB connected.' :
        'Selecting the Disc starts the restore, including the July 2026 SPL. Keep USB connected.';
    return extra.checked ? 'Keep the Disc connected. If the bootloader update is interrupted, the Disc may not boot.' :
        'This replaces Recovery, not MainOS. Keep the Disc connected until installation finishes.';
}

function select() {
    size.textContent = `${(selected().downloadBytes / 1048576).toFixed(1)} MiB`;
    firmware.disabled = versions.length === 1;
    if (afterFlash) afterFlash.disabled = false;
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

function success(result, job, finish) {
    const verified = install ?
        (result.writtenBlocks ? 'SDCR installed and verified.' : 'SDCR already matched. Nothing was written.') :
        (result.writtenBlocks ? 'Restore verified.' : 'Everything already matched. Nothing was written.');
    const message = `${verified} ${requests[finish]} requested.`;
    if (finish === 'maskrom') return `${message} Look for the X2000 USB device again.`;
    if (finish === 'poweroff') return `${message} Unplug USB now. If the Disc stays on, hold Power until the backlight turns off.`;
    if (!install) return message;
    const next = job.targets.includes('spl') ? 'Hold PLAY when powering on to open SDCR.' :
        'In CFW Installer, choose Reboot to recovery to open SDCR.';
    return `${message} ${next}`;
}

async function run() {
    if (action.disabled) return;
    const finish = afterFlash?.value ?? 'reboot';
    const request = requests[finish];
    firmware.disabled = scope.disabled = action.disabled = true;
    if (afterFlash) afterFlash.disabled = true;
    progress({message: install ? 'Choose the X2000 USB device to start installation.' : 'Select the X2000 USB device.'});
    try {
        const job = selected(finish);
        const callbacks = {
            onProgress: progress,
            onReport(text) { report.textContent = `${text}\nAfter verification: ${request}.`; },
        };
        if (install) callbacks.onBackup = preserve;
        const result = await job.flash(callbacks);
        progress({message: success(result, job, finish)});
    } catch (error) {
        if (error.cancelled) {
            select();
            progress({message: `No Disc selected. Nothing was written. ${install ? instruction() : 'Select the Disc to start restoring.'}`});
            return;
        }
        status.classList.add('danger');
        const task = install ? 'Installation' : 'Restore';
        if (error.verified) {
            const advice = finish === 'maskrom' ? 'If the X2000 device does not reappear, enter Mask ROM manually.' :
                finish === 'poweroff' ? 'Check the Disc and power it off manually if needed.' :
                'If the Disc stays in Mask ROM, restart it manually.';
            progress({message: `${task} verified. ${request} not confirmed: ${error.message} ${advice}`});
        } else {
            progress({message: `${task} stopped. ${error.message} ${error.mayHaveWritten ? 'The write may be incomplete. Keep USB connected. Do not retry blindly.' : 'No NAND writes.'}`});
        }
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
    if (keepSPL) keepSPL.checked = false;
    if (afterFlash) {
        afterFlash.value = 'reboot';
        afterFlash.closest('details').hidden = false;
    }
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
