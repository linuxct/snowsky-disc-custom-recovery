// SPDX-License-Identifier: AGPL-3.0-or-later
import {catalog, downloadSize, prepare} from './kit.mjs';
import {WebRom} from './usb.mjs';
import {Rescue} from './restore.mjs';

const panel = document.querySelector('#disc-rescue');
const field = id => panel.querySelector(`#${id}`);
const firmware = field('firmware'), mainos = field('mainos'), action = field('rescue-action');
const status = field('rescue-status'), meter = field('rescue-progress'), cancel = field('rescue-cancel');
const confirmation = field('rescue-confirm'), input = field('rescue-phrase');
let versions, kit, rom, session, phase, phrase;
const supported = Boolean(window.isSecureContext && navigator.usb && window.top === window);
const mib = n => `${(n / 1048576).toFixed(1)} MiB`;

function progress(message, current, total) {
    meter.hidden = !total;
    if (total) {
        meter.max = total;
        meter.value = current;
        message += ` · ${Math.floor(current / total * 100)}%`;
    }
    status.textContent = message;
}

function controls(next, title) {
    phase = next;
    firmware.disabled = mainos.disabled = next !== 'select';
    action.textContent = title;
    action.disabled = !supported || next === 'busy' || next === 'stopped' || next === 'confirm';
    cancel.hidden = next !== 'connect' && next !== 'confirm';
    confirmation.hidden = next !== 'confirm';
    if (next !== 'confirm') input.value = '';
}

function select() {
    const version = versions[firmware.selectedIndex];
    field('scope-note').textContent = mainos.checked ?
        'Also replaces the installed MainOS kernel and filesystem. No automatic backup.' :
        'Restores the factory SPL and Recovery. Leaves MainOS installed.';
    field('scope-note').classList.toggle('danger', mainos.checked);
    controls('select', `Prepare firmware · ${mib(downloadSize(version, mainos.checked))}`);
    if (!supported) progress('Open this page directly in Chrome with WebUSB, or use the offline scripts below.');
}

async function close() {
    const connection = rom;
    rom = session = kit = phrase = null;
    if (connection) await connection.close();
}

async function stop(error, armed) {
    controls('stopped', 'Stopped');
    status.classList.add('danger');
    progress(`${error.message} ${armed ? 'Restoration incomplete or uncertain. Keep USB connected. Do not retry or restart blindly.' : 'No NAND writes. Power off and re-enter Mask ROM before reconnecting.'}`);
    await close();
}

function guard(event) {
    event.preventDefault();
    event.returnValue = true;
}

async function run() {
    const step = phase;
    if (!['select', 'connect', 'confirm'].includes(step)) return;
    const armed = step === 'confirm';
    const answer = input.value;
    if (armed && answer !== phrase) return;
    let wake;
    try {
        if (step === 'select') {
            controls('busy', 'Preparing…');
            progress('Downloading and checking SHA-256. No USB access.');
            kit = await prepare(versions[firmware.selectedIndex], mainos.checked, progress);
            controls('connect', 'Connect and inspect');
            progress(`FiiO ${kit.tag} verified. Connect one Disc in Mask ROM. Inspection is read-only.`);
            return;
        }
        if (step === 'connect') {
            controls('busy', 'Inspecting…');
            progress('Select the X2000 USB device. No NAND writes.');
            // No await before the chooser: requestDevice needs the click activation.
            rom = await WebRom.open();
            rom.signal.addEventListener('abort', () => {
                if (phase === 'confirm') void stop(new Error('Disc disconnected.'), false);
            }, {once: true});
        } else {
            controls('busy', 'Restoring…');
            window.addEventListener('beforeunload', guard);
        }
        wake = await navigator.wakeLock?.request('screen').catch(() => null);
        if (!armed) {
            session = new Rescue(rom, kit, progress);
            const report = await session.inspect();
            rom.signal.throwIfAborted();
            field('rescue-report').textContent = report.summary;
            phrase = report.phrase;
            if (phrase) {
                field('required-phrase').textContent = phrase;
                input.value = '';
                controls('confirm', kit.mainos ? 'Restore including MainOS' : 'Restore SPL and Recovery');
                progress('Inspection complete. No NAND writes yet.');
                status.scrollIntoView({block: 'center'});
                return;
            }
            progress('All selected images already match. No NAND writes. You can power off.');
        } else {
            await session.restore(answer);
            progress('All selected images verified. Release PLAY, power off and restart.');
        }
        controls('stopped', 'Verified');
        await close();
    } catch (error) {
        if (step === 'select') {
            select();
            progress(`Preparation failed: ${error.message}`);
        } else if (step === 'connect' && !rom && error.name === 'NotFoundError') {
            controls('connect', 'Connect and inspect');
            progress('No Disc selected. No writes.');
        } else await stop(error, armed);
    } finally {
        if (armed) window.removeEventListener('beforeunload', guard);
        await wake?.release().catch(() => {});
    }
}

cancel.addEventListener('click', async () => {
    const connected = Boolean(rom);
    controls('busy', 'Closing…');
    await close();
    field('rescue-report').textContent = '';
    select();
    progress(connected ? 'No writes. Power off and enter Mask ROM again for a new inspection.' : 'No device accessed.');
});
input.addEventListener('input', () => { action.disabled = phase !== 'confirm' || input.value !== phrase; });
action.addEventListener('click', run);
mainos.addEventListener('change', select);
firmware.addEventListener('change', select);
try {
    versions = await catalog();
    firmware.replaceChildren(...versions.map(v => new Option(`FiiO ${v.tag} · Recovery v${v.recovery}`, v.tag)));
    firmware.selectedIndex = 0;
    mainos.checked = false;
    progress('Downloads are verified before you connect. Nothing is uploaded.');
    select();
} catch (error) {
    progress(`Cannot load firmware: ${error.message} Use the offline scripts below.`);
}
