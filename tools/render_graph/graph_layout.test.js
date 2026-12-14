'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const {arrangeGraph, cardBox, inactive, nodeKey, planFlows, ribbonWidth, slotTop} = require('./graph_layout');
const {render} = require('./render_graph');
const reference = require('./fixtures/sankey_reference.json');
const {nodes, connections} = reference;

test('inactive nodes move below the active graph without displacing its routes', async () => {
    const byId = new Map(nodes.map(node => [node.id, node]));
    const styles = new Map(connections.map(edge => [edge.id, {
        width: edge.in_plan ? ribbonWidth(byId.get(edge.from[0]).outputs[edge.from[1]].channels) : 1.5,
    }]));
    const cards = nodes.map(node => {
        const outgoing = connections.filter(edge => edge.from[0] === node.id);
        const dimensions = cardBox({node, width: 128, minHeight: 74, queueHeight: 0, hub: !!node.slots,
            firstSlot: slotTop, outgoing, styles});
        return {node, width: 128, ...dimensions};
    });
    const {layout} = await arrangeGraph(cards, connections, styles);
    const boxes = new Map(layout.children.map(box => [box.id, box]));
    const activeBottom = Math.max(...nodes.filter(node => !inactive(node)).map(node => {
        const box = boxes.get(nodeKey(node.id));
        return box.y + box.height;
    }));
    for (const node of nodes.filter(inactive))
        assert.ok(boxes.get(nodeKey(node.id)).y > activeBottom);

    const anchors = new Map(layout.children.flatMap(box => box.ports.map(port =>
        [port.id, {x: box.x + port.x, y: box.y + port.y}])));
    for (const edge of connections) {
        const sections = layout.edges.find(route => route.id === String(edge.id)).sections;
        const start = sections[0].startPoint;
        const end = sections[sections.length - 1].endPoint;
        const expectedStart = anchors.get(`out-${edge.id}`);
        const expectedEnd = anchors.get(`in-${edge.to[0]}-${edge.to[1]}`);
        assert.ok(Math.hypot(start.x - expectedStart.x, start.y - expectedStart.y) < 0.001, `Edge #${edge.id} source`);
        assert.ok(Math.hypot(end.x - expectedEnd.x, end.y - expectedEnd.y) < 0.001, `Edge #${edge.id} target`);
    }
});

test('the SVG includes every physical port, including empty mixer inputs and unused outputs', async () => {
    const svg = await render({...reference, connections: connections.filter(edge => edge.to[0] !== 10 || edge.to[1] !== 3)});
    const expected = nodes.flatMap(node => [
        ...node.inputs.map((_, i) => `input-${node.id}-${i}`),
        ...node.outputs.map((_, i) => `output-${node.id}-${i}`),
    ]).sort();
    const markers = [...svg.matchAll(/id="((?:input|output)-\d+-\d+)"/g)].map(match => match[1]).sort();
    assert.deepEqual(markers, expected);
    assert.match(svg, /id="input-10-3">\s*<title>In 3:[^\n]*\n0 connections<\/title>\s*<rect class="port empty"/);
    assert.match(svg, /id="output-11-0">\s*<title>Out 0:[^\n]*\n0 connections<\/title>\s*<rect class="port empty"/);
    assert.match(svg, /id="output-1-0">\s*<title>Out 0:[^\n]*\n2 connections<\/title>/);
});

test('a bound backend supplies the endpoint title and visible diagnostics', async () => {
    const playback = {...nodes.find(node => node.id === 13), name: 'Speakers',
        device_status: {state: 'waiting', error: 'DEVLOST'}};
    const backend = {node: playback.id, type: 'WasapiPlayback', device: {rate: 44100, channels: 2, format: 'F32LE'},
        async: true, fir: true, drift_ppm: -43.5683975, max_frames: 441, state: 'Stopped', error: 'DEVLOST',
        error_message: 'Device disconnected', operation: 'GetBuffer', hresult: 0x88890004};
    const svg = await render({version: 1, engine: reference.engine, nodes: [playback], connections: [], backends: [backend]});
    const card = svg.slice(svg.indexOf('id="node-13"'));
    const labels = [...card.matchAll(/<text\b[^>]*>([^<]*)<\/text>/g)].map(match => match[1]);
    assert.deepEqual(labels, ['#13 WasapiPlayback (Speakers)', '48k/2ch/F32P', 'Device 44.1k/2ch/F32LE',
        'ASRC -43.57 ppm · FIR', 'Max batch 441f', 'State Stopped', 'Error DEVLOST', 'Device disconnected',
        'GetBuffer · HRESULT 0x88890004', 'Queue 1440/1920 (75%)', 'WAITING']);
    assert.doesNotMatch(svg, /external-backends|backend-link/);
});

test('Player rows show only voices with a file name and keep their slot indices', async () => {
    const spec = {rate: 48000, channels: 2, format: 'F32P'};
    const player = {id: 1, type: 'Player', in_plan: true, inputs: [], outputs: [spec, spec],
        player: {capacity: 1920, slots: [
            {online: true, high: false, frames: 960},
            {online: false, high: false, frames: null},
            {online: true, high: false, frames: 0},
            {online: false, high: false, frames: null},
        ]}};
    const snapshot = {version: 1, engine: reference.engine, connections: [], backends: []};
    const voiceRows = async node => {
        const svg = await render({...snapshot, nodes: [node]});
        assert.match(svg, /id="output-1-0"/);
        assert.match(svg, /id="output-1-1"/);
        return [...svg.matchAll(/<text\b[^>]*>(Voice [^<]*)<\/text>/g)].map(match => match[1]);
    };
    assert.deepEqual(await voiceRows({...player, player_status: {online: true, gain: 1, voices: [
        {phase: 'playing', file: '提示 & <alarm>.wav', high: true, gain: 0.5},
        {phase: 'idle', file: null, high: false, gain: null},
        {phase: 'draining', file: 'music.wav', high: false, gain: 0},
        {phase: 'priming', file: 'next.wav', high: false, gain: 0.800000012},
    ]}}), [
        'Voice 0 · 提示 &amp; &lt;alarm&gt;.wav',
        'Voice 2 · music.wav',
        'Voice 3 · next.wav',
    ]);
    assert.deepEqual(await voiceRows(player), []);
});

test('network cards show tokens and distinguish the receive outputs', async () => {
    const spec = {rate: 48000, channels: 2, format: 'F32P'};
    const tx = {id: 2, type: 'NetTx', in_plan: true, inputs: [spec], outputs: [],
        queue: {capacity: 1920, frames: 240}, net_tx: {send_token: 255}};
    const rx = {id: 3, type: 'NetRx', in_plan: true, inputs: [], outputs: [spec, spec], net_rx: {recv_token: 0}};
    const svg = await render({version: 1, engine: reference.engine, nodes: [tx, rx], backends: [],
        connections: [{id: 1, from: [3, 1], to: [2, 0], in_plan: true}]});
    assert.match(svg, />#2 NetTx \[token 255\]<\/text>/);
    assert.match(svg, />#3 NetRx \[token 0\]<\/text>/);
    assert.match(svg, />48k\/2ch\/F32P<\/text>/);
    assert.match(svg, />Out 0 \[Normal\] \[Empty\]<\/text>/);
    assert.match(svg, />Out 1 \[High\]<\/text>/);
    assert.match(svg, /id="output-3-1">\s*<title>Out 1 \[High\]:/);
    assert.match(svg, />ONLINE<\/text>/);
    assert.doesNotMatch(svg, /PREFILL|steady:|Bound: undefined|class="target"/);
});

test('port-level imute and omute render muted ribbons and labels', async () => {
    const spec = {rate: 48000, channels: 2, format: 'F32P', muted: false};
    const muted = {...spec, muted: true};
    const rx = {id: 1, type: 'NetRx', in_plan: true, inputs: [], outputs: [muted, spec], net_rx: {recv_token: 0}};
    const mixer = {id: 2, type: 'Mixer', in_plan: true, inputs: [spec, muted], outputs: [spec],
        slots: [{high: false, suppressed: false}, {high: false, suppressed: false}]};
    const sink = {id: 3, type: 'Playback', in_plan: true, inputs: [spec], outputs: []};
    const svg = await render({version: 1, engine: reference.engine, nodes: [rx, mixer, sink], backends: [],
        connections: [
            {id: 1, from: [1, 0], to: [2, 0], in_plan: true},
            {id: 2, from: [1, 1], to: [2, 1], in_plan: true},
            {id: 3, from: [2, 0], to: [3, 0], in_plan: true},
        ]});
    assert.match(svg, />Out 0 \[Normal\] \[MUTE\]<\/text>/);
    assert.match(svg, />Slot 1 \[MUTE\]<\/text>/);
    assert.match(svg, /id="output-1-0">\s*<title>Out 0 \[Normal\]: 48k\/2ch\/F32P \[MUTE\]/);
    assert.match(svg, /id="input-2-1">\s*<title>In 1: 48k\/2ch\/F32P \[MUTE\]/);
    assert.match(svg, /Muted/);
});

test('parallel ribbons share an output span and preserve distinct mixer input slots', async () => {
    const stereo = {channels: 2};
    const nodes = [
        {id: 1, in_plan: true, inputs: [], outputs: [stereo, stereo]},
        {id: 2, in_plan: true, inputs: [stereo, stereo], outputs: [stereo]},
        {id: 3, in_plan: false, inputs: [stereo], outputs: []},
    ];
    const edges = [
        {id: 1, from: [1, 0], to: [2, 0]},
        {id: 2, from: [1, 0], to: [3, 0]},
        {id: 3, from: [1, 1], to: [2, 1]},
    ];
    const active = {width: ribbonWidth(2), palette: 'flow'};
    const styles = new Map([[1, active], [2, {width: 1.5, paused: true}], [3, active]]);
    const cards = nodes.map(node => ({
        node, width: 96, ...cardBox({node, width: 96, minHeight: 74, queueHeight: 0, hub: node.id !== 3,
            firstSlot: slotTop, outgoing: edges.filter(edge => edge.from[0] === node.id), styles}),
    }));
    const {layout} = await arrangeGraph(cards, edges, styles, {1: [0, 8], 2: [210, 8], 3: [210, 155]});
    const cardsById = new Map(cards.map(card => [card.box.id, card]));
    const flows = planFlows(layout, layout.children, edges, styles, true);
    const [first, second] = cards[0].outputs;
    assert.deepEqual(first.branches.map(branch => branch.id), [1, 2]);
    assert.deepEqual(second.branches.map(branch => branch.id), [3]);
    assert.ok(first.top + first.span < second.top);
    const starts = flows.map(flow => flow.drawing.points[0]);
    assert.deepEqual(starts.map(point => point.x), [96, 96, 96]);
    assert.equal(starts[0].y - active.width / 2, 8 + first.top + 0.5);
    assert.equal(starts[1].y + styles.get(2).width / 2, 8 + first.top + first.span - 0.5);
    assert.equal(starts[2].y, 8 + slotTop + cards[0].rowHeight);
    assert.deepEqual(flows[0].drawing.points.at(-1), {x: 210, y: 8 + slotTop});
    assert.deepEqual(flows[2].drawing.points.at(-1), {x: 210, y: 8 + slotTop + cards[1].rowHeight});
});

test('rendering leaves the source snapshot unchanged across layouts', async () => {
    const copy = structuredClone(reference);
    await render(reference);
    await render({...reference, positions: undefined});
    assert.deepEqual(reference, copy);
});

test('invalid graph references fail before layout', async () => {
    await assert.rejects(render({...reference, nodes: [...nodes, nodes[0]]}), /duplicate node ID/);
    await assert.rejects(render({...reference, connections: [...connections, connections[0]]}), /duplicate connection ID/);
    const bad = {...connections[0], from: [nodes[0].id, 999]};
    await assert.rejects(render({...reference, connections: [bad]}), /Invalid connection address/);
});

test('the shared CLI fixture preserves draft, network, player and detached device information', async () => {
    const svg = await render(require('../../tests/data/mixed_snapshot.json'));
    for (const label of ['PENDING COMMIT', 'Nodes in plan 3/4', 'Routes in plan 2/3', 'Cost 120 µs (1.2%)',
        'notice.wav', '#2 NetTx [token 13]', 'WAITING', '#3 Matrix', 'PAUSED', 'archive.wav',
        'Out 1 [High] [Off-plan]', '>Inactive<'])
        assert.ok(svg.includes(label), label);
    assert.match(svg, /id="output-1-0">\s*<title>Out 0 \[Normal\][^\n]+\n2 connections/);
});

test('every card can be looked up by ID and the legend only shows used route styles', async () => {
    const svg = await render(reference);
    const titles = [...svg.matchAll(/class="node-title">#(\d+) /g)].map(match => Number(match[1]));
    assert.deepEqual(titles, nodes.map(node => node.id));
    assert.match(svg, />Slot 3 \[Off-plan\]</);
    const legend = svg.split('id="legend"')[1];
    for (const label of ['Audio', 'High priority', 'Muted', 'Queue warning', 'Inactive'])
        assert.ok(legend.includes(label), label);
    assert.doesNotMatch(legend, /Suppressed/);
});

test('meter readings and alerts remain visible and safe in a standalone SVG', async () => {
    const meter = {id: 3, type: 'Meter', in_plan: true, inputs: [{rate: 48000, channels: 1, format: 'F32P'}],
        outputs: [], summary: 'peak=-5dB rms=-12dB', alerts: ['clip=4', 'A & <B>']};
    const svg = await render({version: 1, engine: {...reference.engine, missed_periods: 2},
        nodes: [meter], connections: [], backends: []});
    assert.match(svg, />MISSED 2</);
    assert.match(svg, />peak=-5dB rms=-12dB</);
    assert.match(svg, /class="alert">clip=4</);
    assert.match(svg, /class="alert">A &amp; &lt;B&gt;</);
    assert.doesNotMatch(svg, /id="legend"/);
});

test('named positions require a unique match, ID positions allow shared names', async () => {
    const spec = {rate: 48000, channels: 1, format: 'F32P'};
    const source = {id: 17, type: 'Capture', name: '主 <A&B>', inputs: [], outputs: [spec],
        device_status: {state: 'online'}};
    const snapshot = {version: 1, engine: reference.engine, nodes: [source], connections: [], backends: [],
        positions: {'@主 <A&B>': [30, 40]}};
    const svg = await render(snapshot);
    assert.match(svg, /id="node-17" data-name="主 &lt;A&amp;B&gt;" transform="translate\(30 40\)"/);
    assert.match(svg, /#17 Capture \(主 &lt;A&amp;B&gt;\)/);
    const shared = {...snapshot, nodes: [source, {...source, id: 18}]};
    await assert.rejects(render(shared), /Ambiguous position/);
    await render({...shared, positions: undefined});
    const byId = await render({...shared, positions: {17: [10, 20], 18: [500, 20]}});
    assert.match(byId, /id="node-18" [^>]*translate\(500 20\)/);
});
