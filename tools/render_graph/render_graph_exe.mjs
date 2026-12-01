import * as os from 'qjs:os';
import * as std from 'qjs:std';
import {runCli} from './render_graph.js';

globalThis.setTimeout = os.setTimeout;
globalThis.clearTimeout = os.clearTimeout;

const windows = os.platform === 'win32';

function windowsPath(file) {
    const [absolute, error] = os.realpath(file);
    if (error)
        throw new Error(`${file}: ${std.strerror(-error)}`);
    return absolute.replaceAll('/', '\\');
}

function defaultOutput(input) {
    const file = windows ? windowsPath(input) : input;
    const start = file.lastIndexOf(windows ? '\\' : '/') + 1;
    const dot = file.lastIndexOf('.');
    return `${dot > start ? file.slice(0, dot) : file}.svg`;
}

function samePath(input, output) {
    if (windows)
        return windowsPath(input).toLowerCase() === windowsPath(output).toLowerCase();
    const [source, sourceError] = os.stat(input);
    const [target, targetError] = os.stat(output);
    return !sourceError && !targetError && source.dev === target.dev && source.ino === target.ino;
}

function read(file) {
    const text = std.loadFile(file);
    if (text === null)
        throw new Error(`Cannot read ${file}`);
    return text;
}

function write(file, text) {
    const error = {};
    const output = std.open(file, 'wb', error);
    if (!output)
        throw new Error(`${file}: ${std.strerror(error.errno)}`);
    try {
        output.puts(text);
        if (output.error() || output.flush() < 0)
            throw new Error(`Cannot write ${file}`);
    } finally {
        if (output.close() < 0)
            throw new Error(`Cannot close ${file}`);
    }
}

try {
    if (scriptArgs.length === 1 && scriptArgs[0] === '--licenses') {
        std.puts(LICENSES);
    } else {
        const program = argv0.split(windows ? /[\\/]/ : '/').at(-1);
        await runCli(program, scriptArgs, {defaultOutput, samePath, read, write});
    }
} catch (error) {
    std.err.puts(`${error.message}\n`);
    std.exit(1);
}
