const input = document.querySelector('input[type=file]');
const restart = document.querySelector('header button');
const shell = document.querySelector('#shell');
const terminal = document.querySelector('#terminal');
const output = document.querySelector('#output');
const form = document.querySelector('form');
const command = document.querySelector('#command');
const logs = {boot: document.querySelector('#boot'), trace: document.querySelector('#trace')};
let stop;

function run(interactive = false) {
    stop?.();
    const file = input.files[0];
    terminal.hidden = form.hidden = true;
    shell.disabled = true;
    output.textContent = command.value = '';
    logs.boot.textContent = 'Starting illumos…';
    logs.trace.textContent = file ? 'Waiting for boot_ufs…' : 'Waiting for a UFS boot archive…';
    for (const log of Object.values(logs)) log.removeAttribute('data-failed');

    const worker = new Worker('./boot/worker.mjs', {type: 'module'});
    let current = 'boot', timer;
    function arm() {
        timer = setTimeout(() => fail('Guest timed out'), interactive ? 30000 : 60000);
    }
    function finish() {
        clearTimeout(timer);
        worker.onmessage = worker.onerror = form.onsubmit = null;
        worker.terminate();
        form.hidden = true;
        shell.disabled = !file;
        stop = undefined;
    }
    function fail(message) {
        logs[current].textContent = message;
        logs[current].toggleAttribute('data-failed', true);
        if (current === 'boot') logs.trace.textContent = 'Linker test skipped.';
        finish();
    }
    form.onsubmit = event => {
        event.preventDefault();
        if (command.disabled) return;
        if (new TextEncoder().encode(command.value).length > 4095) {
            command.setCustomValidity('Use at most 4095 bytes per line.');
            command.reportValidity();
            return;
        }
        command.disabled = true;
        worker.postMessage({line: command.value});
        command.value = '';
        arm();
    };
    worker.onerror = event => fail(event.message || 'Could not load the startup worker.');
    worker.onmessage = ({data}) => {
        if (data.failed) return fail(data.text);
        if (data.output != null) {
            terminal.hidden = false;
            output.textContent = data.output;
            output.scrollTop = output.scrollHeight;
        }
        logs[data.target].textContent = data.text;
        if (data.done) return finish();
        current = 'trace';
        if (!interactive && file && data.target === 'trace') {
            // The boot can spend minutes in the repository. Allow a fresh
            // shell immediately and time out only if progress stops.
            shell.disabled = false;
            clearTimeout(timer);
            arm();
        }
        if (data.waiting) {
            clearTimeout(timer);
            logs.trace.textContent = 'Korn shell is waiting for input.';
            form.hidden = command.disabled = false;
            command.focus();
        }
    };
    arm();
    stop = finish;
    worker.postMessage({file, shell: interactive});
}

command.oninput = () => command.setCustomValidity('');
input.onchange = restart.onclick = () => run();
shell.onclick = () => run(true);
run();
