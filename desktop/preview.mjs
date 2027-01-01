import {guestURL, Visits} from './guest-url.mjs';
import {show} from './window.mjs';

const $ = id => document.getElementById(id);
const command = $('command'), port = $('previewPort'), queued = $('queuedGet');
const frame = $('previewBody'), tab = $('previewTab');
const hint = $('previewHint').textContent;
const refresh = $('refreshGet'), get = $('getNow');
const address = $('guestAddress'), links = $('pageLinks'), status = $('previewStatus');
const back = $('guestBack'), forward = $('guestForward');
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
    back.disabled = locked || !visits.at(-1);
    forward.disabled = locked || !visits.at(1);
    refresh.disabled = locked || !visits.current;
    address.disabled = $('guestGo').disabled = get.disabled = $('queueGet').disabled = locked;
}

function fetchPage(url, step = 0) {
    if (!request || get.disabled) return;
    if (!url) {
        status.textContent = 'Enter an HTTP address on 127.0.0.1 or localhost.';
        return;
    }
    cancel();
    if (step) visits.move(step);
    else visits.add(url);
    pending = url;
    controls(true);
    address.value = url.href;
    status.textContent = 'Waiting for the guest…';
    frame.hidden = true;
    frame.removeAttribute('srcdoc');
    links.replaceChildren();
    tab.hidden = false;
    openPane('preview');
    request(Number(url.port || 80), url.pathname + url.search);
}

$('browser').onclick = () => {
    tab.hidden = false;
    openPane('preview');
    if (!visits.current) {
        address.value = 'http://127.0.0.1:' + port.value + '/';
        status.textContent = 'Start a guest server in Settings → Network, then visit its address here.';
    }
    address.select();
};
$('guestBar').onsubmit = event => {
    event.preventDefault();
    const value = address.value.trim();
    fetchPage(guestURL(value, value.startsWith('/') ? visits.current : undefined));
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

$('queueGet').onclick = () => {
    if (!port.reportValidity()) return;
    if (command.form.hidden || command.disabled) {
        $('previewHint').textContent = 'Start a shell and wait for its prompt to prepare a preview.';
        return;
    }
    nextPort = port.valueAsNumber;
    $('previewHint').textContent = hint;
    queued.querySelector('span').textContent = 'Next command · GET / on guest port ' + nextPort;
    queued.hidden = false;
    // Only insert an example. The user can edit the response before submitting.
    if (!command.value) {
        command.value = "printf 'HTTP/1.0 200 OK\\r\\nContent-Type: text/html\\r\\n\\r\\n" +
            "<h1>Hello from SmartOS</h1><p>%s</p>' \"$(uname -a)\" | nc -4 -l 127.0.0.1 " + nextPort;
        command.dispatchEvent(new Event('input'));
    }
    openPane('screen');
    $('screen').scrollTop = $('screen').scrollHeight;
};

function parse(response) {
    const data = new TextDecoder('utf-8', {fatal:true}).decode(response);
    const end = data.indexOf('\r\n\r\n');
    if (end < 0) throw Error('Expected an HTTP response with CRLF headers.');
    const [status, ...lines] = data.slice(0, end).split('\r\n');
    if (!/^HTTP\/1\.[01] [1-5]\d\d(?: [ -~]*)?$/.test(status))
        throw Error('Expected an HTTP/1.x response.');
    const body = data.slice(end + 4);
    let type;
    for (const line of lines) {
        const i = line.indexOf(':');
        if (i <= 0) throw Error('Invalid HTTP headers.');
        const name = line.slice(0, i).trim().toLowerCase();
        const value = line.slice(i + 1).trim();
        if (name === 'transfer-encoding' || name === 'content-encoding')
            throw Error('Send an uncompressed response without transfer encoding.');
        if (name === 'content-type') type = value.split(';')[0].trim().toLowerCase();
        if (name === 'content-length' &&
            (!/^\d+$/.test(value) || Number(value) !== new TextEncoder().encode(body).length))
            throw Error('Incomplete HTTP response.');
    }
    if (type && type !== 'text/html' && type !== 'text/plain')
        throw Error('Only HTML and plain text can be previewed.');
    return {status, body, html: type === 'text/html'};
}

// Parse in an inert template. Rebuild only static structure and text, stripping
// all attributes, links, active content, refresh directives and resource URLs.
const allowed = new Set(('article section header main footer div p h1 h2 h3 h4 h5 h6 ' +
    'ul ol li br hr span b strong i em s small blockquote code pre table thead tbody tr th td').split(' '));
function copyText(source, dest) {
    for (const child of source.childNodes) {
        if (child.nodeType === Node.TEXT_NODE) dest.append(child.data);
        else if (allowed.has(child.localName) || child.localName === 'a') {
            const tag = document.createElement(child.localName === 'a' ? 'span' : child.localName);
            // Keep guest URLs out of the frame. Only a deliberate click in
            // the toolbar can send a new GET to this same guest listener.
            if (child.localName === 'a' && links.childElementCount < 16) {
                const url = guestURL(child.getAttribute('href'), visits.current);
                if (url) {
                    const link = document.createElement('button');
                    link.textContent = (child.textContent.trim() || url.pathname).slice(0, 72);
                    link.title = url.href;
                    link.onclick = () => fetchPage(url);
                    links.append(link);
                }
            }
            copyText(child, tag);
            dest.append(tag);
        }
    }
}

function page({body, html}) {
    const output = document.createElement('div');
    if (html) {
        const template = document.createElement('template');
        template.innerHTML = body;
        copyText(template.content, output);
    } else {
        const pre = document.createElement('pre');
        pre.textContent = body;
        output.append(pre);
    }
    return '<!doctype html><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" ' +
        'content="default-src \'none\'; form-action \'none\'; base-uri \'none\'">' + output.innerHTML;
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
        frame.hidden = tab.hidden = true;
        visits = new Visits();
        pending = undefined;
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
        pending = undefined;
        address.value = visits.current.href;
        links.replaceChildren();
        controls(false);
        const label = '127.0.0.1:' + port + ' · ';
        tab.hidden = false;
        try {
            if (size === -146) throw Error('No matching guest listener. Start the server and try again.');
            if (size === -145) throw Error('The guest did not finish its response in five seconds.');
            if (size === -16) throw Error('A preview is already running.');
            if (size < 0 && size !== -79) throw Error('The guest could not open this connection.');
            if (size < 0) throw Error('Response exceeds 16 KiB.');
            if (!size) throw Error('The server sent no response.');
            const result = parse(response);
            frame.srcdoc = page(result);
            frame.hidden = false;
            status.textContent = label + result.status;
        } catch (error) {
            frame.hidden = true;
            frame.removeAttribute('srcdoc');
            links.replaceChildren();
            status.textContent = label + error.message;
        }
        if (!document.querySelector('dialog').open) show('preview');
    }
};
