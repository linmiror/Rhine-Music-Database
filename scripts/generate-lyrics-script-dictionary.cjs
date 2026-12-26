// Generates the bundled OpenCC-derived TSV tables for lyric script conversion.
// Usage:
//   node scripts/generate-lyrics-script-dictionary.cjs [--source <pinned-dir>] [--check]
// Without --source the pinned OpenCC ver.1.4.2 files are fetched from GitHub.
const crypto = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');

const ROOT = path.resolve(__dirname, '..');
const OPENCC_VERSION = 'ver.1.4.2';
const BASE_URL = 'https://raw.githubusercontent.com/BYVoid/OpenCC/' + OPENCC_VERSION + '/';
const LICENSE = {
    name: 'LICENSE',
    upstreamPath: 'LICENSE',
    bytes: 9165,
    sha256: 'B534E465949558EEC2597B04F5092B5E161236A68DFBFD04D547592AC3964308',
};
const TABLES = [
    {
        name: 'STCharacters',
        upstreamPath: 'data/dictionary/STCharacters.txt',
        outputPath: 'Qt/resources/lyrics-script/st-characters.tsv',
        bytes: 36026,
        sha256: 'A0CA1601C70648CF48B33C3C6210CCBECC5C7EEAD4B4C3DAF76587BA2C03582B',
    },
    {
        name: 'STPhrases',
        upstreamPath: 'data/dictionary/STPhrases.txt',
        outputPath: 'Qt/resources/lyrics-script/st-phrases.tsv',
        bytes: 1007834,
        sha256: 'F6EAB5E5C6DD7640597878D3DFC6599EE1279D2BC91561EADD8E114194E2925A',
    },
    {
        name: 'TSCharacters',
        upstreamPath: 'data/dictionary/TSCharacters.txt',
        outputPath: 'Qt/resources/lyrics-script/ts-characters.tsv',
        bytes: 104516,
        sha256: '737C21C66F55A419DD6956CB3089476CDEFC5A36877452631617696DF1E5D925',
    },
    {
        name: 'TSPhrases',
        upstreamPath: 'data/dictionary/TSPhrases.txt',
        outputPath: 'Qt/resources/lyrics-script/ts-phrases.tsv',
        bytes: 8786,
        sha256: '362FA1B9A7D6EDD04B462A32E12C9FEF3ADAE822AB1DEE9C83561CC37C06CB1F',
    },
];

function sha256(buffer) {
    return crypto.createHash('sha256').update(buffer).digest('hex').toUpperCase();
}

function parseArgs(argv) {
    let source = null;
    let check = false;
    for (let at = 0; at < argv.length; at++) {
        if (argv[at] === '--source') {
            source = argv[++at];
            if (!source) throw new Error('--source requires a directory');
        } else if (argv[at] === '--check') {
            check = true;
        } else {
            throw new Error('unknown argument: ' + argv[at]);
        }
    }
    return { source, check };
}

function verify(name, buffer, expected) {
    if (buffer.length !== expected.bytes) {
        throw new Error(name + ': expected ' + expected.bytes + ' bytes, got ' + buffer.length);
    }
    const actual = sha256(buffer);
    if (actual !== expected.sha256) {
        throw new Error(name + ': SHA256 mismatch: expected ' + expected.sha256 + ', got ' + actual);
    }
}

function localPinned(source, file, candidates) {
    const names = file === 'LICENSE' ? candidates : candidates;
    for (const candidate of names) {
        const target = path.join(source, candidate);
        if (fs.existsSync(target) && fs.statSync(target).isFile()) return target;
    }
    throw new Error('pinned file not found under ' + source + ': ' + names.join(', '));
}

async function readUpstream(source, entry, kind) {
    let buffer;
    if (source) {
        const candidates =
            kind === 'license'
                ? ['opencc-LICENSE', 'LICENSE']
                : ['opencc-ver.1.4.2-' + entry.name + '.txt', entry.name + '.txt', entry.upstreamPath];
        const file = localPinned(source, entry.name, candidates);
        buffer = fs.readFileSync(file);
    } else {
        const url = BASE_URL + entry.upstreamPath;
        const response = await fetch(url);
        if (!response.ok) {
            throw new Error('download failed (' + response.status + '): ' + url);
        }
        buffer = Buffer.from(await response.arrayBuffer());
    }
    verify(entry.name, buffer, entry);
    return buffer;
}

function parseTable(entry, buffer) {
    const text = new TextDecoder('utf-8', { fatal: true }).decode(buffer);
    const rows = [];
    const seen = new Set();
    let comments = 0;
    let blanks = 0;
    let multiValue = 0;
    const lines = text.split(/\r?\n/);
    for (let number = 0; number < lines.length; number++) {
        const line = lines[number];
        if (line.startsWith('#')) {
            comments++;
            continue;
        }
        if (line.trim() === '') {
            blanks++;
            continue;
        }
        const fields = line.split('\t');
        if (fields.length !== 2 || fields[0].length === 0 || fields[1].length === 0) {
            throw new Error(entry.name + ':' + (number + 1) + ': expected key<TAB>values');
        }
        const key = fields[0];
        if (key !== key.trim() || fields[1] !== fields[1].trim()) {
            throw new Error(entry.name + ':' + (number + 1) + ': unexpected surrounding whitespace');
        }
        const candidates = fields[1].split(/\s+/);
        if (candidates.some((candidate) => candidate.length === 0)) {
            throw new Error(entry.name + ':' + (number + 1) + ': empty candidate');
        }
        if (candidates.length > 1) multiValue++;
        const keyLength = [...key].length;
        for (const candidate of candidates) {
            if ([...candidate].length !== keyLength) {
                throw new Error(
                    entry.name +
                        ':' +
                        (number + 1) +
                        ': code point length mismatch for ' +
                        key +
                        ' -> ' +
                        candidate,
                );
            }
        }
        if (seen.has(key)) {
            throw new Error(entry.name + ':' + (number + 1) + ': duplicate key ' + key);
        }
        seen.add(key);
        rows.push(key + '\t' + candidates[0] + '\n');
    }
    if (rows.length === 0) throw new Error(entry.name + ': no entries');
    const output = Buffer.from(rows.join(''), 'utf8');
    return { output, entries: rows.length, comments, blanks, multiValue };
}

async function main() {
    const { source, check } = parseArgs(process.argv.slice(2));
    const license = await readUpstream(source, LICENSE, 'license');
    const results = [];
    for (const entry of TABLES) {
        const upstream = await readUpstream(source, entry, 'table');
        const parsed = parseTable(entry, upstream);
        results.push({ entry, ...parsed });
    }

    let mismatch = false;
    for (const result of results) {
        const target = path.join(ROOT, result.entry.outputPath);
        const expected = result.output;
        const actual = fs.existsSync(target) ? fs.readFileSync(target) : null;
        const same = actual !== null && actual.equals(expected);
        console.log(
            result.entry.name +
                ': ' +
                result.entries +
                ' entries, upstream ' +
                result.entry.bytes +
                ' B ok, output ' +
                expected.length +
                ' B ' +
                sha256(expected) +
                ' (comments ' +
                result.comments +
                ', blanks ' +
                result.blanks +
                ', multi-value ' +
                result.multiValue +
                ')',
        );
        if (check) {
            console.log('  ' + result.entry.outputPath + ': ' + (same ? 'OK' : 'MISMATCH'));
            if (!same) mismatch = true;
            continue;
        }
        fs.mkdirSync(path.dirname(target), { recursive: true });
        fs.writeFileSync(target, expected);
    }

    const licenseTarget = path.join(ROOT, 'licenses/OpenCC/LICENSE');
    const licenseSame = fs.existsSync(licenseTarget) && fs.readFileSync(licenseTarget).equals(license);
    console.log('LICENSE: ' + license.length + ' B ' + sha256(license));
    if (check) {
        console.log('  licenses/OpenCC/LICENSE: ' + (licenseSame ? 'OK' : 'MISMATCH'));
        if (!licenseSame) mismatch = true;
        if (mismatch) throw new Error('generated files are out of date');
        console.log('check passed');
        return;
    }
    fs.mkdirSync(path.dirname(licenseTarget), { recursive: true });
    fs.writeFileSync(licenseTarget, license);
}

main().catch((error) => {
    console.error(error instanceof Error ? error.message : String(error));
    process.exitCode = 1;
});
