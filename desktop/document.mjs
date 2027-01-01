import {guestURL} from './guest-url.mjs';

// Parse in an inert template. Rebuild only static structure and text, stripping
// all attributes, links, active content, refresh directives and resource URLs.
const allowed = new Set(('article section header main footer div p h1 h2 h3 h4 h5 h6 ' +
    'ul ol li br hr span b strong i em s small blockquote code pre table thead tbody tr th td').split(' '));
// Emit only simple tag selectors and literal values. Never give a stylesheet
// from the guest to the host CSS parser or carry URLs into the frame.
const properties = new Map([
    ['color', /^#(?:[\da-f]{3}|[\da-f]{6})$/],
    ['background-color', /^#(?:[\da-f]{3}|[\da-f]{6})$/],
    ['font-weight', /^(normal|bold|[1-9]00)$/],
    ['font-style', /^(normal|italic)$/],
    ['font-family', /^(serif|sans-serif|monospace)$/],
    ['text-align', /^(left|center|right)$/]
]);

export function staticStyles(css) {
    const rules = [];
    for (const rule of css.toLowerCase().split('}').slice(0, -1)) {
        const parts = rule.split('{');
        if (parts.length !== 2) continue;
        const tag = parts[0].trim();
        if (!allowed.has(tag) && tag !== 'body') continue;
        const styles = [];
        for (const field of parts[1].split(';')) {
            const pair = field.split(':');
            if (pair.length !== 2) continue;
            const name = pair[0].trim(), value = pair[1].trim();
            if (properties.get(name)?.test(value)) styles.push(name + ':' + value);
        }
        if (styles.length) rules.push(tag + '{' + styles.join(';') + '}');
    }
    return rules.join('');
}

export function guestDocument(result, base, links, navigate, load) {
    const output = document.createElement('div');
    let images = 0, css = '', sheet;
    const nonce = btoa(String.fromCharCode(...crypto.getRandomValues(new Uint8Array(16))));
    function copyText(source, dest) {
        for (const child of source.childNodes) {
            if (child.nodeType === Node.TEXT_NODE) dest.append(child.data);
            else if (child.localName === 'link' && !sheet && links.childElementCount < 16 &&
                child.getAttribute('rel')?.toLowerCase() === 'stylesheet') {
                const url = guestURL(child.getAttribute('href'), base);
                if (!url) continue;
                sheet = document.createElement('button');
                sheet.textContent = 'Load styles';
                sheet.title = url.href;
                sheet.onclick = () => load(url, 'css', body => {
                    css = staticStyles(body);
                    if (!css) throw Error('No supported styles in this sheet.');
                    sheet.remove();
                });
                links.append(sheet);
            } else if (child.localName === 'img' && images < 4 && links.childElementCount < 16) {
                const url = guestURL(child.getAttribute('src'), base);
                if (!url) continue;
                images++;
                const alt = (child.getAttribute('alt') || url.pathname).slice(0, 72);
                const slot = document.createTextNode('[' + alt + ']');
                dest.append(slot);
                const button = document.createElement('button');
                button.textContent = 'Load image · ' + alt;
                button.title = url.href;
                button.onclick = () => load(url, 'png', png => {
                    const img = document.createElement('img');
                    img.alt = alt;
                    img.src = png;
                    slot.replaceWith(img);
                    button.remove();
                });
                links.append(button);
            } else if (allowed.has(child.localName) || child.localName === 'a') {
                const tag = document.createElement(child.localName === 'a' ? 'span' : child.localName);
                // Keep guest URLs out of the frame. Only a deliberate click in
                // the toolbar can send a new GET to this same guest listener.
                if (child.localName === 'a' && links.childElementCount < 16) {
                    const url = guestURL(child.getAttribute('href'), base);
                    if (url) {
                        const link = document.createElement('button');
                        link.textContent = (child.textContent.trim() || url.pathname).slice(0, 72);
                        link.title = url.href;
                        link.onclick = () => navigate(url);
                        links.append(link);
                    }
                }
                copyText(child, tag);
                dest.append(tag);
            }
        }
    }
    const {body, html, png} = result;
    if (png) {
        const image = document.createElement('img');
        image.src = png;
        output.append(image);
    } else if (html) {
        const template = document.createElement('template');
        template.innerHTML = body;
        copyText(template.content, output);
    } else {
        const pre = document.createElement('pre');
        pre.textContent = body;
        output.append(pre);
    }
    return () => '<!doctype html><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" ' +
        "content=\"default-src 'none'; img-src data:; style-src 'nonce-" + nonce +
        "'; form-action 'none'; base-uri 'none'\">" +
        (css ? '<style nonce="' + nonce + '">' + css + '</style>' : '') + output.innerHTML;
}
