import {guestDocument} from './document.mjs';
import {parse} from './response.mjs';
import {guestURL, jsonBody, Visits} from './guest-url.mjs';
import {show} from './window.mjs';

const $ = id => document.getElementById(id);
const command = $('command'), port = $('previewPort'), queued = $('queuedGet');
const frame = $('previewBody'), tab = $('previewTab');
const hint = $('previewHint').textContent;
const refresh = $('refreshGet'), get = $('getNow');
const address = $('guestAddress'), links = $('pageLinks'), status = $('previewStatus');
const back = $('guestBack'), forward = $('guestForward');
const api = $('guestApi'), body = $('guestJson'), post = $('sendJson');
let render, resource;
let nextPort, request, pending, visits = new Visits();

function cancel() {
    nextPort = undefined;
    queued.hidden = true;
}

$('cancelGet').onclick = cancel;
function openPane(id) {
    $('close').click();
    if ($('window').hidden) $('restore').click();
    show(id);
}

function controls(busy) {
    const locked = busy || !request;
    body.disabled = post.disabled = locked;
    for (const button of $('vmLinks').querySelectorAll('button')) button.disabled = locked;
    back.disabled = locked || !visits.at(-1);
    forward.disabled = locked || !visits.at(1);
    refresh.disabled = locked || !visits.current;
    address.disabled = $('guestGo').disabled = get.disabled = $('queueGet').disabled = $('systemReport').disabled = locked;
}

function loadResource(url, kind, insert) {
    if (!request || get.disabled || !render) return;
    cancel();
    pending = url;
    resource = {kind, apply: insert};
    controls(true);
    status.textContent = 'Waiting for the guest resource…';
    request(Number(url.port || 80), url.pathname + url.search);
}

function clearApi() {
    api.open = false;
    body.value = '';
}

function fetchPage(url, step = 0, json) {
    if (!request || get.disabled) return;
    if (!url) {
        status.textContent = 'Enter an HTTP address on 127.0.0.1 or localhost.';
        return;
    }
    cancel();
    // History stores addresses alone. Revisiting an address always sends GET.
    clearApi();
    if (step) visits.move(step);
    else visits.add(url);
    render = undefined;
    pending = url;
    controls(true);
    address.value = url.href;
    status.textContent = 'Waiting for the guest…';
    frame.hidden = true;
    frame.removeAttribute('srcdoc');
    links.replaceChildren();
    tab.hidden = false;
    openPane('preview');
    request(Number(url.port || 80), url.pathname + url.search, json);
}

for (const button of $('vmLinks').querySelectorAll('button')) {
    button.onclick = () => fetchPage(guestURL('127.0.0.1:9090/' + button.dataset.path));
}
$('browser').onclick = () => {
    tab.hidden = false;
    openPane('preview');
    if (!visits.current) {
        address.value = 'http://127.0.0.1:' + port.value + '/';
        status.textContent = $('vmLinks').hidden ?
            'Start a guest server in Settings → Network, then visit its address here.' :
            'Choose a VM service request or enter another guest address.';
    }
    address.select();
};
function destination() {
    const value = address.value.trim();
    return guestURL(value, value.startsWith('/') ? visits.current : undefined);
}
$('guestBar').onsubmit = event => {
    event.preventDefault();
    fetchPage(destination());
};
post.onclick = () => {
    if (!jsonBody(body.value)) {
        status.textContent = 'Enter valid JSON up to 8 KiB.';
        body.focus();
        return;
    }
    fetchPage(destination(), 0, body.value);
};
back.onclick = () => fetchPage(visits.at(-1), -1);
forward.onclick = () => fetchPage(visits.at(1), 1);
refresh.onclick = () => fetchPage(visits.current);
get.onclick = () => {
    if (port.reportValidity()) fetchPage(guestURL('127.0.0.1:' + port.valueAsNumber));
};

$('backgroundExample').onclick = () => {
    if (!port.reportValidity()) return;
    if (command.form.hidden || command.disabled || command.value) {
        $('previewHint').textContent = 'Start a shell and clear its prompt to insert the example.';
        return;
    }
    cancel();
    $('previewHint').textContent = hint;
    // The shell owns the request counter. The server stops after ten visits.
    command.value = "(i=0; while ((++i<=10)); do printf 'HTTP/1.0 200 OK\\r\\nContent-Type: text/html\\r\\n\\r\\n" +
        "<h1>Visit %d</h1><p>SmartOS</p><a href=/status>View status</a>' \"$i\" | nc -4 -l 127.0.0.1 " + port.valueAsNumber +
        " || break; done) &";
    command.dispatchEvent(new Event('input'));
    openPane('screen');
    $('screen').scrollTop = $('screen').scrollHeight;
};

$('queueGet').onclick = () => queuePreview(false);
$('systemReport').onclick = () => queuePreview(true);
function queuePreview(report) {
    if (!port.reportValidity()) return;
    if (command.form.hidden || command.disabled) {
        $('previewHint').textContent = 'Start a shell and wait for its prompt to prepare a preview.';
        return;
    }
    if (report && command.value) {
        $('previewHint').textContent = 'Clear the prompt to insert the system report.';
        return;
    }
    nextPort = port.valueAsNumber;
    $('previewHint').textContent = hint;
    queued.querySelector('span').textContent = 'Next command · GET / on guest port ' + nextPort;
    queued.hidden = false;
    // Only insert an example. The user can edit the response before submitting.
    if (!command.value) {
        // Gather the report before nc listens. The guest can accept a
        // connection before all the command substitutions in a pipe finish.
        command.value = report ?
            "(report=$(uname -a; print; print Zones; zoneadm list -cv; print; print 'File systems'; " +
            "df -k; print; print Processes; ps -eo pid,ppid,comm); " +
            "printf 'HTTP/1.0 200 OK\\r\\nContent-Type: text/plain\\r\\n\\r\\n%s\\n' \"$report\" " +
            "| nc -4 -l 127.0.0.1 " + nextPort + ")" :
            "printf 'HTTP/1.0 200 OK\\r\\nContent-Type: text/html\\r\\n\\r\\n" +
            "<h1>Hello from SmartOS</h1><p>%s</p>' \"$(uname -a)\" | nc -4 -l 127.0.0.1 " + nextPort;
        command.dispatchEvent(new Event('input'));
    }
    openPane('screen');
    $('screen').scrollTop = $('screen').scrollHeight;
}

export const preview = {
    connect(send) {
        request = send;
        $('browser').disabled = !send;
        controls(false);
    },
    reset() {
        cancel();
        frame.removeAttribute('srcdoc');
        frame.hidden = tab.hidden = $('vmLinks').hidden = true;
        clearApi();
        visits = new Visits();
        pending = render = resource = undefined;
        address.value = '';
        links.replaceChildren();
        $('previewStatus').textContent = '';
        $('previewHint').textContent = hint;
    },
    takePort() {
        const selected = nextPort;
        if (selected) controls(true);
        cancel();
        return selected;
    },
    receive({port, size, response}) {
        if (!pending) visits.add(guestURL('127.0.0.1:' + port));
        const insert = resource;
        pending = resource = undefined;
        address.value = visits.current.href;
        if (!insert) links.replaceChildren();
        controls(false);
        const label = '127.0.0.1:' + port + ' · ';
        tab.hidden = false;
        try {
            if (size === -146) throw Error('No matching guest listener. Start the server and try again.');
            if (size === -145) throw Error('The guest did not finish its response in five seconds.');
            if (size === -16) throw Error('A preview is already running.');
            if (size < 0 && size !== -79) throw Error('The guest could not open this connection.');
            if (size < 0) throw Error('Response exceeds 1 MiB.');
            if (!size) throw Error('The server sent no response.');
            const result = parse(response);
            if (insert) {
                if (!result[insert.kind] || !/^HTTP\/1\.[01] 200\b/.test(result.status))
                    throw Error(insert.kind === 'css' ? 'Expected a CSS stylesheet from this server.' :
                        'Expected a PNG image from this server.');
                insert.apply(result.png ?? result.body);
            } else {
                render = guestDocument(result, visits.current, links, fetchPage, loadResource);
            }
            frame.srcdoc = render();
            frame.hidden = false;
            status.textContent = label + result.status;
        } catch (error) {
            if (!insert) {
                render = undefined;
                frame.hidden = true;
                frame.removeAttribute('srcdoc');
                links.replaceChildren();
            }
            status.textContent = label + error.message;
        }
        if (!document.querySelector('dialog').open) show('preview');
    }
};
