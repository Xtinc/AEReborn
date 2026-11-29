'use strict';

const {execFileSync} = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const {buildSync} = require('esbuild');

const utf8Manifest = `<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
    <application xmlns="urn:schemas-microsoft-com:asm.v3">
        <windowsSettings>
            <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
        </windowsSettings>
    </application>
</assembly>
`;

function build() {
    const windows = process.platform === 'win32';
    if (!windows && process.platform !== 'linux')
        throw new Error('Executable packaging is supported on Windows and Linux.');
    if (process.argv.length !== 3)
        throw new Error('Usage: npm run build:exe -- PATH_TO_QJS');

    const filename = windows ? 'render_graph.exe' : 'render_graph';
    const qjs = path.resolve(process.argv[2]);
    const qjsDir = path.dirname(qjs);
    const version = execFileSync(qjs, ['--version'], {encoding: 'utf8'}).trim();
    if (version !== '0.18.0')
        throw new Error('Building the renderer requires QuickJS-ng 0.18.0.');

    const licenseFiles = [
        ['QuickJS-ng', path.join(qjsDir, 'LICENSE')],
        ['mimalloc', path.join(qjsDir, 'LICENSE.mimalloc')],
        ['Apache ECharts', 'echarts/LICENSE'],
        ['Apache ECharts notices', 'echarts/NOTICE'],
        ['zrender', 'zrender/LICENSE'],
        ['tslib', 'tslib/LICENSE.txt'],
        ['tslib copyright notice', 'tslib/CopyrightNotice.txt'],
        ['elkjs (source: https://github.com/kieler/elkjs/tree/8a4fc2e11c1a184daa156cf563961bd860980c5f)', 'elkjs/LICENSE.md'],
    ];
    const licenses = licenseFiles.map(([name, file]) => {
        const source = path.isAbsolute(file) ? file : path.join(__dirname, 'node_modules', file);
        return `${name}\n\n${fs.readFileSync(source, 'utf8').trimEnd()}\n`;
    }).join('\n');

    const outputDir = path.resolve(__dirname, '../build');
    fs.mkdirSync(outputDir, {recursive: true});
    const stagingDir = fs.mkdtempSync(path.join(outputDir, 'render_graph-'));
    try {
        const bundle = path.join(stagingDir, 'app.mjs');
        buildSync({
            entryPoints: [path.join(__dirname, 'render_graph_exe.mjs')],
            outfile: bundle,
            bundle: true,
            platform: 'neutral',
            format: 'esm',
            target: 'es2023',
            external: ['qjs:*', 'node:*'],
            minify: true,
            define: {global: 'globalThis', LICENSES: JSON.stringify(licenses)},
        });

        let launcher = qjs;
        if (windows) {
            // Apply UTF-8 before appending the QuickJS bytecode trailer to the executable.
            launcher = path.join(stagingDir, 'qjs-utf8.exe');
            const manifest = path.join(stagingDir, 'utf8.manifest');
            fs.writeFileSync(manifest, utf8Manifest);
            fs.copyFileSync(qjs, launcher);
            execFileSync('mt.exe', ['-nologo', `-inputresource:${qjs};#1`, '-manifest', manifest,
                `-outputresource:${launcher};#1`], {stdio: 'inherit'});
        }
        const output = path.join(stagingDir, filename);
        execFileSync(launcher, ['--compile', bundle, '--out', output], {stdio: 'inherit'});
        fs.renameSync(output, path.join(outputDir, filename));
    } finally {
        fs.rmSync(stagingDir, {recursive: true, force: true});
    }
}

try {
    build();
} catch (error) {
    console.error(error.message);
    process.exitCode = 1;
}
