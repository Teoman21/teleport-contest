#!/usr/bin/env node
// Livesnap checks against the kit's worked example.
//
// Plays the example's two new games to their export boundaries and compares
// each export with the supplied reference save the way the judge does: the
// kit's own validator and semantic canonicalization (phase2/run-example.mjs)
// are loaded from a copy with its main() removed.  Prints every differing
// path, not only the first.
//
// Each case is also reloaded as the judge reloads a game's own save
// (FIELDS.md section 0): export, close, import that record, export again;
// the two exports must agree (presentation included) and the resumed
// screen must be the one the exporting game showed.
//
//   node scripts/phase2-livesnap-test.mjs [base|quendor] [maxDiffs]

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const ROOT = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..');
const KIT = path.join(ROOT, 'phase2');

async function kitFunctions() {
    let src = fs.readFileSync(path.join(KIT, 'run-example.mjs'), 'utf8');
    src = src.slice(0, src.lastIndexOf('await main()'));
    src = src.replaceAll("new URL('./", `new URL('${pathToFileURL(KIT).href}/`);
    src = src.replace("const HERE = new URL('./', import.meta.url);",
        `const HERE = new URL('${pathToFileURL(KIT).href}/');`);
    src += '\nexport { validateExportedSession, canonicalPortable, loadModule };\n';
    const file = path.join(os.tmpdir(), `run-example-fns-${process.pid}.mjs`);
    fs.writeFileSync(file, src);
    try {
        return await import(pathToFileURL(file).href);
    } finally {
        fs.unlinkSync(file);
    }
}

// Every path where two canonical records differ.
function differences(a, b, at = '$', out = []) {
    if (out.length >= 10000) return out;
    if (Object.is(a, b)) return out;
    const obj = (v) => v !== null && typeof v === 'object';
    if (!obj(a) || !obj(b) || Array.isArray(a) !== Array.isArray(b)) {
        out.push(`${at}: got ${JSON.stringify(a)?.slice(0, 120)}, expected ${JSON.stringify(b)?.slice(0, 120)}`);
        return out;
    }
    if (Array.isArray(a) && a.length !== b.length) {
        out.push(`${at}: length ${a.length}, expected ${b.length}`);
    }
    for (const k of new Set([...Object.keys(a), ...Object.keys(b)])) {
        if (!(k in a)) out.push(`${at}.${k}: missing, expected ${JSON.stringify(b[k])?.slice(0, 120)}`);
        else if (!(k in b)) out.push(`${at}.${k}: unexpected ${JSON.stringify(a[k])?.slice(0, 120)}`);
        else differences(a[k], b[k], `${at}.${k}`, out);
    }
    return out;
}

const CASES = {
    base: { segment: 0, record: 'base.livesnap.json' },
    quendor: { segment: 2, record: 'quendor.livesnap.json' },
};

async function main() {
    const which = process.argv[2] ? [process.argv[2]] : Object.keys(CASES);
    const maxDiffs = Number(process.argv[3] ?? 40);
    const kit = await kitFunctions();
    const schema = JSON.parse(fs.readFileSync(path.join(KIT, 'state/livesnap.schema.json'), 'utf8'));
    const registry = JSON.parse(fs.readFileSync(path.join(KIT, 'state/nethack-5.0.0.json'), 'utf8'));
    const example = JSON.parse(fs.readFileSync(path.join(KIT, 'example/session.json'), 'utf8'));
    const { createSession, importLivesnap } = await import(pathToFileURL(path.join(ROOT, 'phase2-adapter.mjs')).href);
    let failed = 0;
    for (const name of which) {
        const { segment, record } = CASES[name];
        const seg = example.segments[segment];
        const config = seg.config.jsModules
            ? { ...seg.config, jsModules: await Promise.all(seg.config.jsModules.map(kit.loadModule)) }
            : seg.config;
        const { session } = await createSession(config, {});
        let screen = null;
        for (const key of seg.keys) screen = (await session.step(key)).screen;
        const exported = await session.exportLivesnap();
        await session.close();
        const reloaded = await importLivesnap(structuredClone(exported), config, {});
        const again = await reloaded.session.exportLivesnap();
        await reloaded.session.close();
        fs.writeFileSync(path.join(os.tmpdir(), `livesnap-${name}.json`), JSON.stringify(exported, null, 1));
        const expected = JSON.parse(fs.readFileSync(path.join(KIT, 'example', record), 'utf8'));
        let problems = [];
        try {
            kit.validateExportedSession(exported, schema, registry);
        } catch (e) {
            problems.push(`schema: ${e.message}`);
        }
        problems = problems.concat(differences(kit.canonicalPortable(exported, schema),
            kit.canonicalPortable(expected, schema)));
        problems = problems.concat(differences(kit.canonicalPortable(again, schema),
            kit.canonicalPortable(exported, schema), '$reload'));
        problems = problems.concat(differences(again.game.parts.presentation,
            exported.game.parts.presentation, '$reload.presentation'));
        if (JSON.stringify(reloaded.observation.screen) !== JSON.stringify(screen))
            problems.push('$reload: the resumed screen differs from the exporting game\'s');
        if (problems.length) failed++;
        console.log(`${problems.length ? 'FAIL' : 'PASS'} ${name}: ${problems.length} difference(s)`);
        for (const p of problems.slice(0, maxDiffs)) console.log(`   ${p}`);
    }
    process.exitCode = failed ? 1 : 0;
}

await main();
