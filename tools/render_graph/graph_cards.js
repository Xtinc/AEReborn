'use strict';

const {slotTop, ribbonWidth, inactive, cardBox, orderFanouts} = require('./graph_layout');

const colors = {
    ink: '#0F172A', secondary: '#475569', border: '#64748B', inactive: '#94A3B8', suppressed: '#C26A08',
};
const tagHeight = 15;
const value = number => Number(number.toFixed(2));
function textWidth(label, size) {
    let units = 0;
    for (const ch of label)
        units += /[ilI.:'| ]/.test(ch) ? 0.32 : /[MWmw@%]/.test(ch) ? 0.86 : ch.codePointAt(0) > 0xff ? 1 : 0.61;
    return Math.ceil(units * size);
}

const tagWidth = label => textWidth(label, 9) + 12;

const rate = hz => `${hz / 1000}k`;
const specText = spec => spec?.channels ? `${rate(spec.rate)}/${spec.channels}ch/${spec.format}` : 'None';
const queueFraction = queue => queue?.capacity ? Math.max(0, Math.min(1, (queue.frames ?? 0) / queue.capacity)) : 0;
const queueWarning = queue => queueFraction(queue) >= 0.7 || !!(queue?.underrun || queue?.overflow);

function nodeDetails(node) {
    const input = node.inputs[0];
    const output = node.outputs[0];
    if (node.type === 'Convert' && input && output) {
        const changes = [];
        if (input.rate !== output.rate) {
            const suffix = input.format === output.format ? ` ${output.channels === 1 ? '1ch' : output.format}` : '';
            changes.push(`${rate(input.rate)} -> ${rate(output.rate)}${suffix}`);
        }
        if (input.format !== output.format)
            changes.push(`${input.format} -> ${output.format}`);
        return changes.length ? changes : ['passthrough'];
    }
    if (node.gain !== undefined && input && output) {
        const channelMap = input.channels !== output.channels;
        const gain = `Gain ${node.gain.toFixed(2)}${node.gain === 0 ? ' [MUTE]' : ''}`;
        return channelMap ? [`${input.channels}ch -> ${output.channels}ch`, gain] : [gain];
    }
    if (input && output && specText(input) !== specText(output))
        return [specText(input), `-> ${specText(output)}`];
    return input || output ? [specText(output || input)] : [];
}

function nodeStatus(node, running, hub) {
    if (node.paused)
        return node.in_plan ? ['PAUSE PENDING', 'warn'] : ['PAUSED', 'off'];
    if (inactive(node))
        return ['OFF-PLAN', 'off'];
    if (node.device_status?.state === 'waiting')
        return ['WAITING', 'warn'];
    if (node.device_status?.state === 'failed')
        return ['FAILED', 'error'];
    if (node.player_status?.online === false)
        return ['OFFLINE', 'off'];
    if (node.queue) {
        if (!node.queue.online)
            return ['OFFLINE', 'off'];
        return node.queue.steady === false ? ['PREFILL', 'warn'] : ['ONLINE', 'on'];
    }
    if (node.gain === 0)
        return ['MUTE', 'off'];
    if (running && hub)
        return ['ACTIVE', 'on'];
    if (running && (!node.inputs.length || !node.outputs.length))
        return ['ONLINE', 'on'];
    return null;
}

function queueDetails(queue) {
    if (!queue)
        return [];
    const percent = queue.frames == null || !queue.capacity
        ? '' : ` (${Math.round(100 * queue.frames / queue.capacity)}%)`;
    const lines = [`Queue ${queue.frames ?? '--'}/${queue.capacity ?? '--'}${percent}`];
    if (queue.underrun)
        lines.push(`Underrun ${queue.underrun}f`);
    if (queue.overflow)
        lines.push(`Overflow ${queue.overflow}f`);
    return lines;
}

function playerVoiceDetails(node) {
    if (node.type !== 'Player')
        return [];
    const voices = node.player_status?.voices ?? [];
    return voices.flatMap((voice, i) => voice?.file ? ['Voice ' + i + ' · ' + voice.file] : []);
}

function backendDetails(backend, showRunning = false) {
    const asrc = backend.async && (Number.isFinite(backend.drift_ppm) ? `ASRC ${value(backend.drift_ppm)} ppm` : 'ASRC');
    const processing = [asrc, backend.fir && 'FIR'].filter(Boolean).join(' · ');
    const error = backend.error && backend.error !== 'OK' && backend.error;
    const message = error && backend.error_message !== error && backend.error_message;
    const failure = backend.operation && `${backend.operation}${Number.isInteger(backend.hresult)
        ? ` · HRESULT 0x${backend.hresult.toString(16)}` : ''}`;
    return [backend.device?.channels && `Device ${specText(backend.device)}`, processing,
        backend.max_frames > 0 && `Max batch ${backend.max_frames}f`, backend.file,
        backend.state && (showRunning || backend.state !== 'Running') && `State ${backend.state}`,
        error && `Error ${error}`, message, failure].filter(Boolean);
}

function outputLabel(node, port) {
    return `Out ${port}${['NetRx', 'Player'].includes(node.type) ? (port === 0 ? ' [Normal]' : ' [High]') : ''}`;
}

function makeCard({node, backend, incoming, outgoing, styles, running, position}) {
    const type = backend?.type || node.type;
    let title = `#${node.id} ${type}`;
    if (node.name && node.name !== node.type && node.name !== type)
        title += ` (${node.name})`;
    const token = node.type === 'NetTx' ? node.net_tx?.send_token : node.net_rx?.recv_token;
    if (Number.isInteger(token))
        title += ` [token ${token}]`;
    const details = nodeDetails(node);
    if (node.summary && node.type !== 'Matrix')
        details.push(node.summary);
    const alerts = Array.isArray(node.alerts) ? node.alerts.filter(line => typeof line === 'string' && line) : [];
    details.push(...playerVoiceDetails(node));
    if (backend)
        details.push(...backendDetails(backend));
    const deviceError = node.device_status?.error;
    if (deviceError && deviceError !== 'OK' && deviceError !== backend?.error)
        details.push(`Device error ${deviceError}`);
    const queue = queueDetails(node.queue);
    const hub = !!node.slots || node.inputs.length > 1 || node.outputs.length > 1;
    const output = !node.inputs.length;
    const slotPorts = hub ? (output ? node.outputs : node.inputs) : [];
    const slots = slotPorts.map((port, i) => {
        const flags = [];
        if (output) {
            const routes = outgoing.filter(edge => edge.from[1] === i);
            if (port.muted)
                flags.push('MUTE');
            if (!routes.length)
                flags.push('Empty');
            else if (!routes.some(edge => edge.in_plan))
                flags.push('Off-plan');
            const status = flags.length ? ` [${flags.join(' ')}]` : '';
            return {label: outputLabel(node, i) + status, tone: status ? 'off-text' : ''};
        }
        const {high, suppressed, muted: slotMuted} = node.slots?.[i] ?? {};
        const muted = port.muted || slotMuted;
        const link = incoming.get(i);
        if (high)
            flags.push('HIGH');
        if (muted)
            flags.push('MUTE');
        else if (suppressed && !high)
            flags.push('SUPP');
        if (!link?.in_plan)
            flags.push(link ? 'Off-plan' : 'Empty');
        const label = flags.length ? `Slot ${i} [${flags.join(' ')}]` : `Slot ${i}`;
        return {label, tone: muted ? 'off-text' : high ? 'high-text' : suppressed ? 'warn-text'
            : link?.in_plan ? '' : 'off-text'};
    });
    const badge = nodeStatus(node, running, hub);
    const badgeSpan = badge ? tagWidth(badge[0]) + 14 : 0;
    const lines = [...details, ...alerts];
    const width = Math.ceil(Math.max(position?.[2] ?? (node.queue ? 112 : 91), textWidth(title, 12) + 16, badgeSpan,
        ...lines.map(line => textWidth(line, 10) + 16),
        ...queue.map(line => textWidth(line, 10) + 8), ...slots.map(slot => textWidth(slot.label, 10) + 16)));
    const extraHeight = Math.max(0, lines.length - 1) * 12;
    const minHeight = Math.max(position?.[3] ?? 0, node.queue ? 74 : 42, 38 + extraHeight);
    const queueHeight = queue.length ? queue.length * 13 + 5 : 0;
    const firstSlot = Math.max(slotTop, 43 + extraHeight);
    const geometry = cardBox({node, width, minHeight, queueHeight, hub, firstSlot, outgoing, styles});
    return {node, width, title, details, alerts, badge, queue, hub, slots, incoming, ...geometry};
}

function wireStyle(edge, source, target) {
    if (!edge.in_plan || [source, target].some(node => inactive(node) || (node.queue && !node.queue.online)))
        return {width: 1.5, dash: [4, 4], color: colors.inactive, paused: true};
    const slot = target.slots?.[edge.to[1]];
    const sourcePort = source.outputs[edge.from[1]];
    const targetPort = target.inputs[edge.to[1]];
    const width = ribbonWidth(sourcePort.channels);
    if (sourcePort?.muted || targetPort?.muted || slot?.muted || source.gain === 0)
        return {width, palette: 'muted'};
    if (slot?.suppressed && !slot.high)
        return {width: 1.5, dash: [5, 4], color: colors.suppressed};
    if (queueWarning(target.queue))
        return {width, palette: 'warm'};
    const priority = slot?.high || (edge.from[1] === 1 && ['Player', 'NetRx'].includes(source.type));
    return {width, palette: priority ? 'priority' : 'flow'};
}

function buildCards({engine, nodes, connections, anchors, backendByNode, detachedBackends}) {
    const detached = detachedBackends.map(backend => {
        const details = backendDetails(backend, true);
        const width = Math.max(...[backend.type, ...details].map(line => textWidth(line, 10)));
        return {type: backend.type, details, width};
    });
    const styles = new Map();
    const routes = new Map([...nodes.keys()].map(id => [id, {incoming: new Map(), outgoing: []}]));
    for (const edge of connections) {
        const source = nodes.get(edge.from[0]);
        const target = nodes.get(edge.to[0]);
        const style = wireStyle(edge, source, target);
        styles.set(edge.id, style);
        routes.get(source.id).outgoing.push(edge);
        routes.get(target.id).incoming.set(edge.to[1], {in_plan: edge.in_plan,
            width: style.width});
    }
    const cards = [...nodes.values()].map(node => {
        const {incoming, outgoing} = routes.get(node.id);
        return makeCard({node, incoming, styles, backend: backendByNode.get(node.id),
            outgoing: orderFanouts(outgoing, anchors), running: engine.state === 'Running', position: anchors?.[node.id]});
    });
    return {cards, detached, styles};
}

module.exports = {buildCards, colors, tagHeight, value, textWidth, tagWidth, outputLabel, specText,
    queueFraction, queueWarning};
