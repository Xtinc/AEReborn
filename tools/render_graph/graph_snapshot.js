'use strict';

const validId = id => Number.isSafeInteger(id) && id > 0;

function validPort(nodes, address, side) {
    if (!Array.isArray(address) || address.length !== 2)
        return false;
    const [id, port] = address;
    return Number.isInteger(port) && port >= 0 && port < nodes.get(id)?.[side].length;
}

// Offline fixtures need no plan_order. Node and edge membership comes from in_plan.
function readSnapshot(snapshot) {
    if (snapshot?.version !== 1)
        throw new Error("Unsupported diagnostic JSON version " + snapshot?.version);
    const {engine, connections, backends, positions} = snapshot;
    if (typeof engine?.state !== 'string' || ![snapshot.nodes, connections, backends].every(Array.isArray))
        throw new Error('Invalid diagnostics snapshot: missing engine or graph data');
    const nodes = new Map();
    const anchors = positions && {};
    const positioned = positions && new Set();
    for (const node of snapshot.nodes) {
        if (!validId(node?.id) || nodes.has(node.id))
            throw new Error('Invalid diagnostics snapshot: missing or duplicate node ID');
        if (!Array.isArray(node.inputs) || !Array.isArray(node.outputs))
            throw new Error('Invalid port layout for node #' + node.id);
        const name = node.name ?? '';
        if (typeof name !== 'string')
            throw new Error('Invalid diagnostics snapshot: invalid node name');
        if (anchors) {
            const byName = name ? positions['@' + name] : undefined;
            if (byName !== undefined) {
                if (positioned.has(name))
                    throw new Error('Ambiguous position for @' + name + ', use node IDs');
                positioned.add(name);
            }
            anchors[node.id] = positions[node.id] ?? byName;
        }
        const deriveOnline = node.type === 'NetTx' && node.queue && node.queue.online === undefined;
        nodes.set(node.id, deriveOnline
            ? {...node, queue: {...node.queue, online: engine.state === 'Running' && node.in_plan}}
            : node);
    }
    const ids = new Set();
    for (const edge of connections) {
        if (!validId(edge?.id) || ids.has(edge.id))
            throw new Error('Invalid diagnostics snapshot: missing or duplicate connection ID');
        ids.add(edge.id);
        if (!validPort(nodes, edge.from, 'outputs') || !validPort(nodes, edge.to, 'inputs'))
            throw new Error('Invalid connection address for #' + edge.id);
    }
    const backendByNode = new Map();
    const detachedBackends = [];
    for (const backend of backends) {
        if (nodes.has(backend.node))
            backendByNode.set(backend.node, backend);
        else
            detachedBackends.push(backend);
    }
    return {engine, nodes, connections, anchors, backendByNode, detachedBackends};
}

module.exports = {readSnapshot};
