'use strict';

const echarts = require('echarts');
const {nodeKey, portMarkHeight, inactive, placeEdgeLabel} = require('./graph_layout');
const {colors, tagHeight, value, textWidth, tagWidth, outputLabel, specText,
    queueFraction, queueWarning} = require('./graph_cards');

const ribbonPaint = {
    flow: ['#2DD4BF', '#2DD4BF', 0.5],
    priority: ['#4385ED', '#4385ED', 0.64],
    warm: ['#2DD4BF', '#FDE68A', 0.55],
    muted: ['#B6C4D5', '#B6C4D5', 0.65],
};
const margin = 16;
const headerHeight = 58;
const xml = text => String(text).replace(/[\u0000-\u0008\u000b\u000c\u000e-\u001f\ufffe\uffff]/gu, '\ufffd')
    .replace(/[&<>"']/g, ch => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&apos;'})[ch]);

function text(x, y, label, attributes = '') {
    return `<text x="${value(x)}" y="${value(y)}" ${attributes}>${xml(label)}</text>`;
}

function tag(x, y, label, tone) {
    const width = tagWidth(label);
    return `<g><rect class="tag ${tone}" x="${value(x)}" y="${value(y)}" width="${width}" height="${tagHeight}" rx="7.5"/>
        ${text(x + width / 2, y + 10.5, label, 'class="tag-label" text-anchor="middle"')}</g>`;
}

function nodeTitle(node, title, queue) {
    const lines = [title, `In execution plan: ${node.in_plan ? 'yes' : 'no'}`,
        `Paused: ${node.paused ? 'yes' : 'no'}`];
    for (const [dir, ports] of [['Inputs', node.inputs], ['Outputs', node.outputs]]) {
        lines.push(`${dir}:${ports.length ? '' : ' none'}`);
        ports.forEach((spec, i) => lines.push(`  ${i}: ${spec.rate} Hz, ${spec.channels} ch, ${spec.format}${spec.muted ? ' [MUTE]' : ''}`));
    }
    node.slots?.forEach((slot, i) => lines.push(`Slot ${i}: high=${!!slot.high}, muted=${!!(node.inputs[i]?.muted || slot.muted)}, suppressed=${!!slot.suppressed}`));
    if (node.gain !== undefined)
        lines.push(`Gain: ${node.gain}`);
    if (node.queue) {
        const {bound, online, steady, capacity} = node.queue;
        const hasTarget = typeof steady === 'boolean';
        const binding = typeof bound === 'boolean' ? `Bound: ${bound}, online: ` : 'Online: ';
        lines.push(`${binding}${online}${hasTarget ? `, steady: ${steady}` : ''}`, ...queue);
        if (hasTarget)
            lines.push(`Target: ${Math.floor(capacity / 2)} frames`);
    }
    return lines.join('\n');
}

function drawPort(node, side, port, x, y, width, count, caption = '') {
    const input = side === 'input';
    const label = input ? `In ${port}` : outputLabel(node, port);
    const spec = (input ? node.inputs : node.outputs)[port];
    const height = Math.max(portMarkHeight, width);
    const title = `${label}: ${specText(spec)}${spec?.muted ? ' [MUTE]' : ''}\n${count} ${count === 1 ? 'connection' : 'connections'}`;
    return `<g id="${side}-${node.id}-${port}">
        <title>${xml(title)}</title>
        <rect class="port ${count ? 'connected' : 'empty'}" x="${x}" y="${value(y - height / 2)}"
              width="4" height="${value(height)}" rx="1"/>
        ${caption}
    </g>`;
}

function drawInputPorts({node, box, incoming}) {
    return node.inputs.map((_, i) => {
        const link = incoming.get(i);
        return drawPort(node, 'input', i, 0, box.ports[i].y, link?.width ?? 0, link ? 1 : 0);
    }).join('');
}

function drawOutputPorts({node, width, height, outputs}, rows) {
    let lastLabel = -Infinity;
    return outputs.map(({port, top, span, branches}) => {
        const label = `Out ${port}`;
        const x = width - 10;
        const labelLeft = x - textWidth(label, 9) - 3;
        // Source cards with multiple outputs already name each port in a slot row.
        const showLabel = (branches.length > 1 || node.outputs.length > 1) && (node.inputs.length || node.outputs.length === 1);
        const y = showLabel
            ? [top + span / 2 + 3, top + span + 6, top - 1].map(y => Math.max(12, Math.min(height - 4, y)))
                .find(y => y - lastLabel >= 11 && rows.every(row => y + 2 <= row.baseline - row.size
                    || y - 9 >= row.baseline + 2 || labelLeft >= 8 + textWidth(row.label, row.size)))
            : undefined;
        if (y !== undefined)
            lastLabel = y;
        const caption = y === undefined ? '' : text(x, y, label, 'class="edge-label" text-anchor="end"');
        return drawPort(node, 'output', port, width - 4, top + span / 2, span - 1, branches.length, caption);
    }).join('');
}

function drawCard(card, position) {
    const {node, width, height, title, details, alerts, badge, queue, hub, slots, firstSlot, rowHeight} = card;
    const endpoint = node.queue;
    const quiet = inactive(node) || (endpoint && !endpoint.online) || node.gain === 0;
    const fraction = endpoint && !quiet ? queueFraction(endpoint) : 0;
    const warning = endpoint && !quiet && queueWarning(endpoint);
    const fill = quiet ? '#F8FAFC' : hub ? '#E7F0FA' : '#FFFFFF';
    const border = alerts.length || badge?.[1] === 'error' ? '#B91C1C'
        : warning || badge?.[1] === 'warn' ? '#B45309'
        : quiet ? colors.inactive : endpoint ? '#0F766E' : hub ? '#536D85' : colors.border;
    const radius = endpoint || hub ? 8 : 6;
    const waterY = height * (1 - fraction);
    const rows = [{label: title, size: 12, baseline: 19, className: 'node-title'},
        ...details.map((label, i) => ({label, size: 10, baseline: 32 + i * 12, className: 'detail'})),
        ...alerts.map((label, i) => ({label, size: 10, baseline: 32 + (details.length + i) * 12, className: 'alert'})),
        ...slots.map(({label, tone}, i) => ({label, size: 10, baseline: firstSlot + i * rowHeight + 3.5,
            className: `slot ${tone}`}))];
    const lineStart = y => rows.reduce((start, {label, size, baseline}) =>
        y >= baseline - size && y <= baseline + 2
            ? Math.max(start, Math.min(width - 10, 12 + textWidth(label, size))) : start, 0);
    const targetY = height / 2;
    const clip = `water-${node.id}`;
    const water = endpoint ? `<clipPath id="${clip}"><rect width="${width}" height="${height}" rx="${radius}"/></clipPath>
        <g clip-path="url(#${clip})">
            ${fraction > 0 ? `<rect y="${value(waterY)}" width="${width}" height="${value(height - waterY)}"
                fill="${warning ? '#FDE68A' : '#99F6E4'}" fill-opacity="0.58"/>` : ''}
            ${endpoint.capacity && typeof endpoint.steady === 'boolean'
                ? `<path d="M${lineStart(targetY)} ${targetY} H${width}" class="target"/>` : ''}
            ${fraction > 0 ? `<path d="M${lineStart(waterY)} ${value(Math.max(0.5, waterY))} H${width}"
                class="water-line" stroke="${border}"/>` : ''}
        </g>` : '';
    const name = node.name
        ? ` data-name="${xml(node.name)}"` : '';
    return `<g id="${nodeKey(node.id)}"${name} transform="translate(${value(position.x)} ${value(position.y)})">
        <title>${xml(nodeTitle(node, title, queue))}</title>
        <rect width="${width}" height="${height}" rx="${radius}" fill="${fill}"/>
        ${water}
        <rect class="card" width="${width}" height="${height}" rx="${radius}" stroke="${border}"/>
        ${rows.map(({label, baseline, className}) => text(8, baseline, label, `class="${className}"`)).join('')}
        ${drawInputPorts(card)}
        ${drawOutputPorts(card, rows)}
        ${queue.map((line, i) => text(width / 2, height + 13 + i * 13, line,
            `text-anchor="middle" class="queue ${i ? 'warn-text' : ''}"`)).join('')}
        ${badge ? tag(7, -tagHeight / 2, ...badge) : ''}
    </g>`;
}

const definitions = `<style>
    text {font-family: Inter, "Segoe UI", Arial, sans-serif; fill: ${colors.ink}}
    .brand {font-size:15px;font-weight:700}
    .metric {font-size:11px;fill:${colors.secondary}}
    .counts {font-size:11px;font-weight:600;fill:#334155}
    .node-title {font-size:12px;font-weight:700}
    .detail,.queue,.slot {font-size:10px;font-weight:400}
    .alert {font-size:10px;font-weight:700;fill:#B91C1C}
    .detail {fill:${colors.secondary}}
    .edge-label {font-size:9px;font-weight:500;fill:${colors.secondary}}
    .backend-label,.section-title {font-size:10px;font-weight:700}
    .card {fill:none;stroke-width:1.3}
    .target {fill:none;stroke:#94A3B8;stroke-width:1;stroke-dasharray:4 3}
    .water-line {fill:none;stroke-width:1}
    .port.connected {fill:#8BA4B2}
    .port.empty {fill:#F8FAFC;stroke:#94A3B8;stroke-width:0.8}
    .tag {stroke-width:0.7}
    .tag-label {font-size:9px;font-weight:700}
    .on {fill:#DCFCE7;stroke:#86B69C}
    .ready {fill:#E0EAF4;stroke:#9CB1C5}
    .warn {fill:#FEF3C7;stroke:#D97706}
    .off {fill:#F1F5F9;stroke:#CBD5E1}
    .error {fill:#FEE2E2;stroke:#DC2626}
    .off-text {fill:#53657C}
    .warn-text {fill:#B45309}
    .high-text {fill:#1D4E80;font-weight:700}
</style>`;

function drawRoutedStroke({points, curved}, style) {
    const paint = ribbonPaint[style.palette];
    const graphic = {
        z: style.paused ? -2 : -1, silent: true,
        style: {
            fill: 'none', lineWidth: style.width, lineDash: style.dash, lineJoin: 'round',
            opacity: paint?.[2] ?? 1, stroke: style.color || paint?.[0] || colors.inactive,
        },
    };
    if (!curved)
        return {...graphic, type: 'polyline', shape: {points: points.map(({x, y}) => [x, y]), smooth: 0.06}};
    const [start, end] = points;
    const center = (start.x + end.x) / 2;
    return {...graphic, type: 'bezierCurve', shape: {x1: start.x, y1: start.y, x2: end.x, y2: end.y,
        cpx1: center, cpy1: start.y, cpx2: center, cpy2: end.y}};
}

function renderFlows(layout, boxes, flows, cardsById) {
    if (!flows.length)
        return '';
    const bands = [];
    const graphic = [];
    const labels = [];
    const usedLabels = [];
    const labelledFanouts = new Set();
    const spans = flows.flatMap(({drawing}) => drawing.spans);
    for (const {edge, style, drawing} of flows) {
        if (!drawing.curved || !style.palette) {
            graphic.push(drawRoutedStroke(drawing, style));
            continue;
        }
        const {points} = drawing;
        for (let i = 1; i < points.length; i++)
            bands.push({start: points[i - 1], end: points[i], style});
        if (style.palette === 'muted')
            continue;
        const card = cardsById.get(nodeKey(edge.from[0]));
        const source = card.node;
        const output = source.outputs[edge.from[1]];
        const input = source.inputs.length === 1 ? source.inputs[0] : null;
        const changesChannels = input && input.channels !== output.channels;
        const changesSpec = input && (input.rate !== output.rate || input.format !== output.format);
        const port = card.outputs[edge.from[1]];
        const fanout = port.branches.length > 1;
        if (!changesChannels && !changesSpec && (!fanout || labelledFanouts.has(port)))
            continue;
        const label = changesChannels ? `${input.channels}ch -> ${output.channels}ch`
            : `${output.channels}ch ${output.format}`;
        const point = placeEdgeLabel(textWidth(label, 9) + 8, drawing, style.width, boxes, spans, usedLabels);
        if (point) {
            labels.push(text(point.x, point.y, label, 'class="edge-label" text-anchor="middle"'));
            if (fanout)
                labelledFanouts.add(port);
        }
    }

    // Virtual anchors place adjacent ribbons directly at their group's output port.
    // A zero gap and total band width as layout height keep one layout unit equal to one pixel.
    const height = bands.reduce((sum, {style}) => sum + style.width, 0);
    const data = [];
    const links = [];
    bands.forEach(({start, end, style}, index) => {
        const [sourceColor, targetColor, opacity] = ribbonPaint[style.palette];
        const anchor = (name, point, color) => ({
            name, localX: point.x / layout.width, localY: (point.y - style.width / 2) / height,
            itemStyle: {color},
        });
        const source = `source-${index}`;
        const target = `target-${index}`;
        data.push(anchor(source, start, sourceColor), anchor(target, end, targetColor));
        links.push({source, target, value: style.width,
            lineStyle: {color: sourceColor === targetColor ? sourceColor : 'gradient', opacity}});
    });
    const chart = echarts.init(null, null, {renderer: 'svg', ssr: true,
        width: Math.ceil(layout.width), height: Math.ceil(layout.height)});
    try {
        chart.setOption({animation: false, graphic, series: bands.length ? [{
            type: 'sankey', top: 0, left: 0, width: layout.width, height, nodeGap: 0, nodeWidth: 0,
            layoutIterations: 0, silent: true, emphasis: {disabled: true}, itemStyle: {opacity: 0},
            label: {show: false}, lineStyle: {color: 'gradient', curveness: 0.5, opacity: 1}, data, links,
        }] : []});
        const svg = chart.renderToSVGString();
        return svg.slice(svg.indexOf('>') + 1, svg.lastIndexOf('</svg>')) + labels.join('');
    } finally {
        chart.dispose();
    }
}

function detachedSection(backends, width, y) {
    if (!backends.length)
        return {markup: '', height: 0};
    const rows = [];
    let x = 12;
    let rowY = 33;
    let rowHeight = 0;
    for (const {type, details, width: itemWidth} of backends) {
        if (x > 12 && x + itemWidth > width - 12) {
            x = 12;
            rowY += rowHeight + 20;
            rowHeight = 0;
        }
        rows.push(`<g class="detached-backend">
            ${text(x, rowY, type, 'class="backend-label"')}
            ${details.map((line, i) => text(x, rowY + (i + 1) * 12, line, 'class="detail"')).join('')}
        </g>`);
        rowHeight = Math.max(rowHeight, details.length * 12);
        x += itemWidth + 24;
    }
    const height = rowY + rowHeight + 12;
    return {height, markup: `<g id="detached-backends" transform="translate(${margin} ${y})">
        <rect width="${width}" height="${height}" rx="6" fill="#FFFFFF" stroke="#CBD5E1" stroke-dasharray="4 4"/>
        ${text(12, 16, 'Detached Backends', 'class="section-title"')}
        ${rows.join('')}
    </g>`};
}

function flowLegend(flows) {
    const used = new Set(flows.map(({style}) => style.palette || (style.paused ? 'inactive' : 'suppressed')));
    const labels = {flow: 'Audio', priority: 'High priority', muted: 'Muted', warm: 'Queue warning',
        suppressed: 'Suppressed', inactive: 'Inactive'};
    let width = 0;
    const items = [];
    for (const [key, label] of Object.entries(labels)) {
        if (!used.has(key))
            continue;
        const paint = ribbonPaint[key];
        const stroke = paint ? `stroke="${paint[1]}" stroke-width="6" opacity="${paint[2]}"`
            : `stroke="${colors[key]}" stroke-width="2" stroke-dasharray="4 3"`;
        items.push(`<path d="M${width} 0 h20" ${stroke}/>`, text(width + 26, 4, label, 'class="metric"'));
        width += 26 + textWidth(label, 11) + 16;
    }
    return {width, markup: items.join('')};
}

function drawGraph({engine, cards, detached, layout, flows, connections}) {
    const cardsById = new Map(cards.map(card => [card.box.id, card]));
    const boxes = layout.children || [];
    const wires = renderFlows(layout, boxes, flows, cardsById);
    const positions = new Map(boxes.map(box => [box.id, box]));
    const body = cards.length ? wires + cards.map(card => drawCard(card, positions.get(card.box.id))).join('')
        : text(0, 22, 'No graph nodes', 'class="detail"');
    const state = engine.state.toUpperCase();
    const cost = engine.period_ms ? ` (${(engine.tick_us / (10 * engine.period_ms)).toFixed(1)}%)` : '';
    const metrics = `Plan #${engine.plan} · Tick #${engine.tick} · Period ${engine.period_ms} ms · Cost ${engine.tick_us} µs${cost}`;
    const counts = `Nodes in plan ${cards.filter(card => card.node.in_plan).length}/${cards.length} · Routes in plan ${connections.filter(edge => edge.in_plan).length}/${connections.length}`;
    const legend = flowLegend(flows);
    const tagY = 10;
    const stateX = margin + textWidth('AEReborn', 15) + 12;
    const banner = tag(stateX, tagY, state, state === 'RUNNING' ? 'on' : state === 'READY' ? 'ready' : 'off');
    const countsX = stateX + tagWidth(state) + 16;
    const alerts = [];
    if (engine.dirty)
        alerts.push(['PENDING COMMIT', 'warn']);
    if (engine.missed_periods > 0)
        alerts.push([`MISSED ${engine.missed_periods}`, 'error']);
    const alertWidth = alerts.reduce((sum, [label]) => sum + tagWidth(label) + 7, 0);
    const width = Math.ceil(Math.max(layout.width + 2 * margin, 480,
        countsX + textWidth(counts, 11) + alertWidth + 2 * margin,
        Math.max(legend.width, textWidth(metrics, 11)) + 2 * margin,
        ...detached.map(label => label.width + 2 * margin + 24)));
    let alertX = width - margin - alertWidth + 7;
    const right = alerts.map(([label, tone]) => {
        const markup = tag(alertX, tagY, label, tone);
        alertX += tagWidth(label) + 7;
        return markup;
    }).join('');
    const bodyHeight = Math.max(34, layout.height);
    const footerY = headerHeight + margin + bodyHeight + (detached.length ? 18 : 0);
    const footer = detachedSection(detached, width - 2 * margin, footerY);
    const legendY = footerY + footer.height + margin;
    const height = Math.ceil(legendY + (legend.markup ? 31 : 0));
    return `<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="${width}" height="${height}" viewBox="0 0 ${width} ${height}"
     role="img" aria-labelledby="graph-title">
    <title id="graph-title">AEReborn audio graph</title>
    ${definitions}
    <rect width="${width}" height="${height}" fill="#FFFFFF"/>
    <g id="engine-header">
        <title>${xml(`Engine: ${state}\nPeriod: ${engine.period_ms} ms\nPlan: ${engine.plan}\nTick: ${engine.tick}\nTick time: ${engine.tick_us} us\nDirty: ${engine.dirty}\nMissed periods: ${engine.missed_periods}`)}</title>
        <rect width="${width}" height="${headerHeight}" fill="#F8FAFC"/>
        <path d="M0 ${headerHeight} H${width}" stroke="#E2E8F0" stroke-width="1"/>
        ${text(margin, 23, 'AEReborn', 'class="brand"')}
        ${banner}
        ${text(countsX, 22, counts, 'class="counts"')}
        ${text(margin, 44, metrics, 'class="metric"')}
        ${right}
    </g>
    <g id="topology" transform="translate(${margin} ${headerHeight + margin})">${body}</g>
    ${footer.markup}
    ${legend.markup ? `<g id="legend" transform="translate(${margin} ${legendY + 15})">
        <path d="M0 -15 H${width - 2 * margin}" stroke="#E2E8F0"/>${legend.markup}</g>` : ''}
</svg>
`;
}

module.exports = {drawGraph};
