#!/usr/bin/env node
'use strict';

const {readSnapshot} = require('./graph_snapshot');
const {buildCards} = require('./graph_cards');
const {arrangeGraph, planFlows} = require('./graph_layout');
const {drawGraph} = require('./graph_svg');

async function render(snapshot) {
    const graph = readSnapshot(snapshot);
    const {engine, connections, anchors} = graph;
    const {cards, styles, detached} = buildCards(graph);
    const {layout, positioned} = await arrangeGraph(cards, connections, styles, anchors);
    const flows = planFlows(layout, layout.children || [], connections, styles, positioned);
    return drawGraph({engine, cards, detached, layout, flows, connections});
}

async function runCli(program, args, files) {
    const usage = `Usage: ${program} INPUT.json [OUTPUT.svg]`;
    const [input, output, ...extra] = args;
    if (input === '--help' && !output) {
        console.log(usage);
        return;
    }
    if (!input || input.startsWith('--') || extra.length)
        throw new Error(usage);
    const outputPath = output ?? files.defaultOutput(input);
    if (files.samePath(input, outputPath))
        throw new Error('Input and output files must be different.');
    const snapshot = JSON.parse(files.read(input));
    files.write(outputPath, await render(snapshot));
}

if (require.main === module) {
    const fs = require('node:fs');
    const path = require('node:path');
    const files = {
        defaultOutput: input => path.join(path.dirname(input), `${path.parse(input).name}.svg`),
        samePath: (input, output) => path.resolve(input) === path.resolve(output),
        read: file => fs.readFileSync(file, 'utf8'),
        write: (file, text) => fs.writeFileSync(file, text, 'utf8'),
    };
    runCli(path.basename(process.argv[1]), process.argv.slice(2), files).catch(error => {
        console.error(error.message);
        process.exitCode = 1;
    });
}

module.exports = {render, runCli};
