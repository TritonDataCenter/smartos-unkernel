import {show} from './window.mjs';

const $ = id => document.getElementById(id);
const screen = $('screen'), command = $('command'), output = $('output');
const state = $('state'), stop = $('interrupt'), bar = $('shellTabs'), add = $('newTab');

// Keep one accessible command input, preserving drafts and scrollback on
// every tab. Only the foreground tab changes focus or the command timer.
export function terminalTabs(worker, save, restore) {
    const tabs = new Map([[0, {}]]);
    let active = 0;
    const canvas = document.createElement('canvas').getContext('2d');
    function resize() {
        if (bar.hidden || screen.hidden) return;
        const css = getComputedStyle(screen);
        canvas.font = css.fontSize + ' ' + css.fontFamily;
        const width = screen.clientWidth - parseFloat(css.paddingLeft) - parseFloat(css.paddingRight);
        const height = screen.clientHeight - parseFloat(css.paddingTop) - parseFloat(css.paddingBottom);
        const cols = Math.max(1, Math.floor(width / canvas.measureText('0').width));
        const rows = Math.max(1, Math.floor(height / parseFloat(css.lineHeight)));
        for (const [pty, tab] of tabs) {
            if (tab.cols === cols && tab.rows === rows) continue;
            Object.assign(tab, {cols, rows});
            worker.postMessage({action: 'resize', pty, rows, cols});
        }
    }
    const observer = new ResizeObserver(resize);
    observer.observe(screen);

    function activate(index) {
        if (index === active) return;
        const previous = tabs.get(active);
        if (previous) Object.assign(previous, save(), {
            draft: command.value, busy: command.disabled, display: output.textContent,
            status: state.textContent, interrupt: !stop.hidden, scroll: screen.scrollTop
        });
        active = index;
        const tab = tabs.get(index);
        show('screen');
        output.textContent = tab.display ?? '';
        state.textContent = tab.status;
        stop.hidden = !tab.interrupt;
        stop.disabled = false;
        command.value = tab.draft ?? '';
        command.disabled = tab.busy;
        restore(tab);
        screen.scrollTop = tab.scroll ?? screen.scrollHeight;
        if (!command.disabled) command.focus();
        render();
    }

    function render() {
        const fragment = document.createDocumentFragment();
        for (const [index, tab] of tabs) {
            const button = document.createElement('button');
            button.dataset.pty = index;
            button.textContent = 'Shell ' + (index + 1);
            button.setAttribute('aria-pressed', index === active);
            button.title = index ? '/dev/pts/' + index : '/dev/console';
            button.onclick = () => activate(index);
            fragment.append(button);
            if (index) {
                const close = document.createElement('button');
                close.className = 'closeTab';
                close.textContent = '×';
                close.setAttribute('aria-label', 'Close shell ' + (index + 1));
                close.title = 'End this shell and its jobs';
                close.disabled = Boolean(tab.closing);
                close.onclick = () => {
                    tab.closing = close.disabled = true;
                    worker.postMessage({action: 'close', pty: index});
                };
                fragment.append(close);
            }
        }
        add.disabled = tabs.size >= 4;
        bar.replaceChildren(fragment, add);
        bar.querySelector('[aria-pressed=true]').scrollIntoView({block: 'nearest', inline: 'nearest'});
    }

    add.onclick = () => {
        const pty = [1, 2, 3].find(i => !tabs.has(i));
        if (!pty) return;
        tabs.set(pty, {busy: true, status: 'Starting shell'});
        worker.postMessage({action: 'open', pty});
        activate(pty);
    };
    return {
        get id() { return active; },
        receive(data) {
            const index = data.pty ?? 0, tab = tabs.get(index);
            if (!tab) return true;
            if (data.closed) {
                tabs.delete(index);
                if (active === index) activate(0);
                else render();
                if (data.error) $('message').textContent = data.error;
                return true;
            }
            if (data.waiting) {
                if (bar.hidden) {
                    bar.hidden = false;
                    render();
                }
                resize();
            }
            if (index === active) return false;
            if (data.waiting || data.live || data.instructions || data.target === 'output') {
                tab.display = data.output ?? data.text;
                tab.scroll = undefined;
                if (data.waiting) Object.assign(tab, {busy: false, status: 'Shell ready', interrupt: false});
                else if (data.live || data.instructions) tab.interrupt = data.live;
                return true;
            }
            return Boolean(data.completion);
        },
        finish() {
            observer.disconnect();
            bar.hidden = true;
            add.onclick = null;
            bar.replaceChildren(add);
        }
    };
}
