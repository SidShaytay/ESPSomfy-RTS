const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require.resolve('../../data-src/index.js'), 'utf8');
const between = (from, to) => source.slice(source.indexOf(from), source.indexOf(to));
const escapeSource = source.match(/function escapeHtml\(text\) \{[\s\S]*?\n\}/)[0];
const SUN_FLAG = 0x01, SUNNY = 0x20;

class HTMLElement {
    constructor() { this.style = {}; this.attributes = {}; this.options = []; this.innerHTML = ''; }
    setAttribute(name, value) { this.attributes[name] = String(value); }
    getAttribute(name) { return this.attributes[name]; }
    appendChild() {}
    addEventListener() {}
    querySelectorAll() { return []; }
    querySelector() { return new HTMLElement(); }
}

// The page's Somfy class, with one sun button for live updates to find.
function page() {
    const nodes = new Map(), button = new HTMLElement();
    const document = {
        getElementById(id) { if (!nodes.has(id)) nodes.set(id, new HTMLElement()); return nodes.get(id); },
        createElement() { return new HTMLElement(); },
        querySelectorAll(selector) { return selector.startsWith('.button-sunflag') ? [button] : []; }
    };
    const context = { document, HTMLElement, console: { log() {} }, _rooms: [{ roomId: 0, name: 'Home' }], proto: { model: {} } };
    vm.createContext(context);
    vm.runInContext(`${escapeSource} ${between('class Somfy {', 'var somfy = new Somfy();')} this.somfy = new Somfy();`, context);
    context.somfy.setListDraggable = () => {};
    return { somfy: context.somfy, button, controls: (id) => document.getElementById(id).innerHTML };
}
const drawnOn = (html) => html.match(/button-sunflag cmd-button"[^>]*data-on="(\w+)"/)[1];

// What the button sends is the opposite of data-on, so it must show whether the
// sun setting is on, never whether the sun is shining.
for (const [flags, on] of [[0, 'false'], [SUN_FLAG, 'true'], [SUNNY, 'false'], [SUN_FLAG | SUNNY, 'true']]) {
    test(`flags 0x${flags.toString(16)}: the sun button is ${on === 'true' ? 'on' : 'off'} when drawn and when updated`, () => {
        const { somfy, button, controls } = page();
        somfy.setGroupsList([{ groupId: 1, roomId: 0, name: 'G', sortOrder: 0, flags, sunSensor: true, remoteAddress: 2, linkedShades: [] }]);
        assert.equal(drawnOn(controls('divGroupControls')), on);
        somfy.procGroupState({ groupId: 1, flags, sunSensor: true });
        assert.equal(button.getAttribute('data-on'), on);
        somfy.setShadesList([{ shadeId: 1, roomId: 0, name: 'S', sortOrder: 0, shadeType: 0, flags, sunSensor: true, position: 0, remoteAddress: 1 }]);
        assert.equal(drawnOn(controls('divShadeControls')), on);
        somfy.procShadeState({ shadeId: 1, flags, sunSensor: true, position: 0 });
        assert.equal(button.getAttribute('data-on'), on);
    });
}
