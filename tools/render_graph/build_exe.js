'use strict';

const {execFileSync} = require('node:child_process');
const {createHash} = require('node:crypto');
const fs = require('node:fs');
const {setGlobalProxyFromEnv} = require('node:http');
const path = require('node:path');
const {buildSync} = require('esbuild');

const qjsVersion = '0.18.0';
const qjsRepo = 'quickjs-ng/quickjs';
const qjsAssets = {
    'qjs-windows-x86.exe': '79aa85a8208596dc04333e99726c254d43b9e814803f2100ea593341f2c95b0e',
    'qjs-windows-x86_64.exe': 'ff03398d74ea6e6bd3a8e58058f7003225abcac229d7d57775b7aaae812a49c7',
    'qjs-linux-aarch64': '2c005c7171424a598d31c53c8dc4a0ae2e4958eb6fbb37908c885a307c78187c',
    'qjs-linux-armv7': '4bbc426083b4a31f35cbb9471ce6138a8d8db8efdfce15b596597ad60ddd79ac',
    'qjs-linux-riscv64': '8f984e2eda62c07a6d40538b49329f3a21b187ceb34154b7541c8b75fd47f44b',
    'qjs-linux-x86': '6e4e46849f6450a0afc572b8d10a0178d70040314f39669ca98ca8e95f114648',
    'qjs-linux-x86_64': '85ded23b9fabe8c1644fc40a8d2bbdd71157affcbd807359c618cc717ee24d7d',
};

const utf8Manifest = `<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
    <application xmlns="urn:schemas-microsoft-com:asm.v3">
        <windowsSettings>
            <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
        </windowsSettings>
    </application>
</assembly>
`;

function sha256(data) {
    return createHash('sha256').update(data).digest('hex');
}

async function download(url, destination, digest, stagingDir, mode = 0o644) {
    if (fs.existsSync(destination) && sha256(fs.readFileSync(destination)) === digest)
        return;

    console.log(`Downloading ${url}`);
    let data;
    try {
        const response = await fetch(url, {signal: AbortSignal.timeout(60_000)});
        if (!response.ok)
            throw new Error(`HTTP ${response.status}`);
        data = Buffer.from(await response.arrayBuffer());
    } catch (error) {
        throw new Error(`Could not download ${url}: ${error.cause?.message ?? error.message}`);
    }
    if (sha256(data) !== digest)
        throw new Error(`SHA-256 mismatch for ${url}`);

    const temporary = path.join(stagingDir, path.basename(destination));
    fs.writeFileSync(temporary, data, {mode});
    fs.renameSync(temporary, destination);
}

async function prepareQuickJs(buildDir, stagingDir, windows) {
    const arch = {ia32: 'x86', x64: 'x86_64', arm64: 'aarch64', arm: 'armv7', riscv64: 'riscv64'}[process.arch];
    const asset = windows ? `qjs-windows-${arch}.exe` : `qjs-linux-${arch}`;
    const digest = qjsAssets[asset];
    if (!digest)
        throw new Error(`No QuickJS-ng ${qjsVersion} release for ${process.platform}/${process.arch}. Pass a local qjs with npm run build:exe -- PATH_TO_QJS.`);

    if (process.env.https_proxy || process.env.HTTPS_PROXY)
        setGlobalProxyFromEnv?.();
    const cache = path.join(buildDir, `quickjs-ng-${qjsVersion}`);
    fs.mkdirSync(cache, {recursive: true});
    const qjs = path.join(cache, asset);
    await download(`https://github.com/${qjsRepo}/releases/download/v${qjsVersion}/${asset}`,
        qjs, digest, stagingDir, 0o755);
    await download(`https://raw.githubusercontent.com/${qjsRepo}/v${qjsVersion}/LICENSE`,
        path.join(cache, 'LICENSE'), '96f73f9d2a16c21a36b418f06073be26e7d6d5e7c1bc99756b21a4f2c74ef171', stagingDir);
    await download('https://raw.githubusercontent.com/microsoft/mimalloc/v3.1.5/LICENSE',
        path.join(cache, 'LICENSE.mimalloc'), '82ade5d7d9b029044b5fbbc326207fc47c2d44ee4dd71e8a559c36d728217de9', stagingDir);
    return qjs;
}

function manifestTool() {
    for (const directory of (process.env.PATH ?? '').split(path.delimiter)) {
        const mt = path.join(directory, 'mt.exe');
        if (directory && fs.existsSync(mt))
            return mt;
    }

    const programFiles = process.env['ProgramFiles(x86)'] ?? process.env.ProgramFiles;
    const sdkBin = programFiles && path.join(programFiles, 'Windows Kits', '10', 'bin');
    if (sdkBin && fs.existsSync(sdkBin)) {
        const arch = process.arch === 'ia32' ? 'x86' : process.arch;
        const versions = fs.readdirSync(sdkBin).filter(name => /^\d+(\.\d+){3}$/.test(name));
        versions.sort((a, b) => b.localeCompare(a, 'en', {numeric: true}));
        for (const version of versions) {
            const mt = path.join(sdkBin, version, arch, 'mt.exe');
            if (fs.existsSync(mt))
                return mt;
        }
    }
    throw new Error('Windows SDK mt.exe was not found. Install the Windows SDK or use Visual Studio Developer PowerShell.');
}

async function build() {
    const windows = process.platform === 'win32';
    if (!windows && process.platform !== 'linux')
        throw new Error('Executable packaging is supported on Windows and Linux.');
    if (process.argv.length > 3)
        throw new Error('Usage: npm run build:exe [-- PATH_TO_QJS]');

    const filename = windows ? 'render_graph.exe' : 'render_graph';
    const mt = windows ? manifestTool() : null;
    const buildDir = path.resolve(process.env.AEREBORN_RENDER_GRAPH_BUILD_DIR
        || path.join(__dirname, '../../build'));
    const outputDir = path.resolve(process.env.AEREBORN_RENDER_GRAPH_OUTPUT_DIR
        || path.join(buildDir, 'tools/render_graph'));
    fs.mkdirSync(outputDir, {recursive: true});
    const stagingDir = fs.mkdtempSync(path.join(outputDir, 'render_graph-'));
    try {
        console.log(`Preparing QuickJS-ng ${qjsVersion} for ${filename}`);
        const qjs = process.argv[2] === undefined
            ? await prepareQuickJs(buildDir, stagingDir, windows)
            : path.resolve(process.argv[2]);
        const version = execFileSync(qjs, ['--version'], {encoding: 'utf8'}).trim();
        if (version !== qjsVersion)
            throw new Error(`Building the renderer requires QuickJS-ng ${qjsVersion}.`);

        const qjsDir = path.dirname(qjs);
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

        console.log('Bundling renderer assets');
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
            execFileSync(mt, ['-nologo', `-inputresource:${qjs};#1`, '-manifest', manifest,
                `-outputresource:${launcher};#1`], {stdio: 'inherit'});
        }
        const stagedOutput = path.join(stagingDir, filename);
        const output = path.join(outputDir, filename);
        execFileSync(launcher, ['--compile', bundle, '--out', stagedOutput], {stdio: 'inherit'});
        fs.renameSync(stagedOutput, output);
        console.log(`Built ${output}`);
    } finally {
        fs.rmSync(stagingDir, {recursive: true, force: true});
    }
}

build().catch(error => {
    console.error(error.message);
    process.exitCode = 1;
});
