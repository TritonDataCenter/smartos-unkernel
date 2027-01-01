import {show} from './window.mjs';

const $ = id => document.getElementById(id);
const pane = $('monitorPane'), button = $('monitorButton'), rows = $('processRows');
$('toConsole').onclick = () => show('screen');

// Never queue samples behind a busy worker. Reopening the pane requests
// an immediate refresh unless an earlier request is still outstanding.
export function activityMonitor(worker, heap) {
    let timer, pending = false;
    function visible() {
        return !button.hidden && !pane.hidden && !$('window').hidden && !document.hidden;
    }
    function sample() {
        clearTimeout(timer);
        if (!visible() || pending) return;
        pending = true;
        worker.postMessage({monitor: true});
    }
    const observer = new MutationObserver(sample);
    return {
        enable() {
            button.hidden = false;
            for (const el of [pane, $('window')])
                observer.observe(el, {attributes:true, attributeFilter:['hidden']});
            document.addEventListener('visibilitychange', sample);
        },
        receive({processes, stored}) {
            pending = false;
            if (!visible()) return;
            const disk = stored == null ? 'No data disk' : (stored / 1048576).toFixed(2) + ' MiB stored';
            const count = processes.length;
            $('monitorStats').textContent = count + (count === 1 ? ' process' : ' processes') +
                ' · ' + heap + ' MiB kernel heap · ' + disk;
            $('monitorTime').textContent = 'Updated ' + new Date().toLocaleTimeString();
            rows.replaceChildren(...processes.map(values => {
                const tr = document.createElement('tr');
                for (const value of values) tr.insertCell().textContent = String(value);
                return tr;
            }));
            timer = setTimeout(sample, 1000);
        },
        finish() {
            clearTimeout(timer);
            observer.disconnect();
            document.removeEventListener('visibilitychange', sample);
            if (!pane.hidden) show('screen');
            button.hidden = true;
            rows.replaceChildren();
            $('monitorStats').textContent = $('monitorTime').textContent = '';
        }
    };
}
