const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require.resolve('../../data-src/index.js'), 'utf8');
const between = (from, to) => source.slice(source.indexOf(from), source.indexOf(to));
const escapeSource = source.match(/function escapeHtml\(text\) \{[\s\S]*?\n\}/)[0];

const hostile = '<b onclick=x()>&"\'';
const escaped = '&lt;b onclick=x()&gt;&amp;&quot;&#39;';

class HTMLElement {
    constructor() { this.style = {}; this.attributes = {}; this.children = []; this.options = []; this.html = ''; this.text = ''; this.found = {}; this.classList = { add() {}, remove() {} }; }
    set innerHTML(value) { this.html = value; }
    get innerHTML() { return this.html; }
    set textContent(value) { this.text = value; }
    get textContent() { return this.text; }
    setAttribute(name, value) { this.attributes[name] = value; }
    getAttribute(name) { return name in this.attributes ? this.attributes[name] : null; }
    appendChild(child) { this.children.push(child); }
    addEventListener() {}
    querySelectorAll() { return []; }
    querySelector(selector) { return this.found[selector] || (this.found[selector] = new HTMLElement()); }
    getElementsByTagName() { return []; }
    remove() {}
}

function page() {
    const nodes = new Map(), created = [];
    const document = {
        getElementById(id) { if (!nodes.has(id)) nodes.set(id, new HTMLElement()); return nodes.get(id); },
        createElement() { const el = new HTMLElement(); created.push(el); return el; },
        querySelectorAll() { return []; }
    };
    const context = { document, HTMLElement, console: { log() {} }, errors: [], _rooms: [{ roomId: 0, name: 'Home' }],
        HTMLInputElement: class {}, HTMLSelectElement: class {}, proto: { model: {} } };
    vm.createContext(context);
    vm.runInContext(`${escapeSource}
        ${between('class Somfy {', 'var somfy = new Somfy();')}
        ${between('class UIBinder {', 'class Security {').replace(/var ui = new UIBinder\(\);/, '')}
        this.somfy = new Somfy(); this.binder = new UIBinder(); this.escapeHtml = escapeHtml;`, context);
    // The lists attach drag handlers to the rows a browser would have parsed.
    for (const name of ['setListDraggable']) context.somfy[name] = () => {};
    return { context, created, node: (id) => document.getElementById(id) };
}

function assertEscaped(html) {
    assert.ok(html.includes(escaped), 'the name is shown');
    assert.ok(!html.includes('<b onclick'), 'the name is not markup');
}

test('escapeHtml covers text and quoted attributes, and shows nothing for a missing value', () => {
    const { context } = page();
    assert.equal(context.escapeHtml(hostile), escaped);
    assert.equal(context.escapeHtml(0), '0');
    assert.equal(context.escapeHtml(undefined), '');
    assert.equal(context.escapeHtml(null), '');
});

test('room names are text in the lists, the options and the room selector', () => {
    const { context, node } = page();
    context.somfy.setRoomsList([{ roomId: 1, name: hostile, sortOrder: 0 }]);
    for (const id of ['divRoomSelector-list', 'divRoomList', 'selShadeRoom', 'selGroupRoom']) assertEscaped(node(id).innerHTML);
    context.somfy.selectRoom(1);
    const label = node('divRoomSelector').querySelector('span');
    assert.equal(label.textContent, hostile);
    assert.equal(label.innerHTML, '');
});

test('shade and group names are text in the lists and the virtual remote', () => {
    const { context, node, created } = page();
    context._rooms.push({ roomId: 1, name: hostile });
    context.somfy.setShadesList([{ shadeId: 1, roomId: 1, name: hostile, sortOrder: 0, shadeType: 0, flags: 0, position: 0, remoteAddress: 1 }]);
    for (const id of ['divShadeList', 'divShadeControls']) assertEscaped(node(id).innerHTML);
    context.somfy.setGroupsList([{ groupId: 1, roomId: 1, name: hostile, sortOrder: 0, flags: 0, remoteAddress: 2, linkedShades: [] }]);
    for (const id of ['divGroupList', 'divGroupControls']) assertEscaped(node(id).innerHTML);
    assert.equal(created.filter((el) => el.textContent === hostile).length, 2);
    context.somfy.setLinkedShadesList({ groupId: 1, linkedShades: [{ shadeId: 1, name: hostile, remoteAddress: 1 }] });
    assertEscaped(node('divLinkedShadeList').innerHTML);
});

test('a service error shows what the device sent as text', () => {
    const { context } = page();
    const box = context.binder.serviceError(new HTMLElement(), { htmlError: 500, service: hostile, desc: hostile });
    assertEscaped(box.querySelector('.sub-message').innerHTML);
});

test('a bound value is text', () => {
    const { context } = page(), el = new HTMLElement();
    context.binder.setValue(el, hostile);
    assert.equal(el.textContent, hostile);
    assert.equal(el.innerHTML, '');
});

test('no name or device message is put into markup unescaped', () => {
    const code = source.replace(/\/\*[\s\S]*?\*\//g, '').replace(/^\s*\/\/.*$/gm, '');
    assert.deepEqual(code.match(/innerHTML \+?= [\w.[\]]*\.(name|msg|desc|text);/g), null);
    assert.deepEqual(code.match(/^.*(innerHTML|html|div(Cfg|Ctl|Opts)) \+?= .*\$\{\w+\.(name|msg|desc)\}.*$/gm), null);
    assert.deepEqual(code.match(/errorMessage\((el, )?\w+\.(desc|message|msg)\b/g), null);
});
