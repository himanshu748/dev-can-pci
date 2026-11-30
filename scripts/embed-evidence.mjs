#!/usr/bin/env node
// Injects a real verify-qnx.sh run.json artifact into web/evidence.html for offline judge review.
// Usage: node scripts/embed-evidence.mjs <path/to/run.json> [path/to/web/evidence.html]

import { readFile, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = resolve(fileURLToPath(new URL('..', import.meta.url)));

async function main() {
  const args = process.argv.slice(2);
  if (args.length < 1) {
    console.error('Usage: node scripts/embed-evidence.mjs <run.json> [web/evidence.html]');
    process.exit(1);
  }

  const runJsonPath = resolve(args[0]);
  const evidenceHtmlPath = args[1] ? resolve(args[1]) : resolve(ROOT, 'web/evidence.html');

  const rawJson = await readFile(runJsonPath, 'utf8');
  let evidence;
  try {
    evidence = JSON.parse(rawJson);
  } catch (err) {
    console.error(`Failed to parse JSON at ${runJsonPath}: ${err.message}`);
    process.exit(1);
  }

  if (typeof evidence !== 'object' || evidence === null) {
    console.error('Evidence JSON must be an object.');
    process.exit(1);
  }

  if (evidence.status !== 'pending_qnx_guest_capture') {
    const required = ['schema_version', 'checks', 'os'];
    for (const key of required) {
      if (!(key in evidence)) {
        console.error(`Missing required verify-qnx.sh field '${key}' in ${runJsonPath}`);
        process.exit(1);
      }
    }
  }

  const html = await readFile(evidenceHtmlPath, 'utf8');
  const pattern = /(<script\s+id="embedded-evidence"\s+type="application\/json">)[\s\S]*?(<\/script>)/;
  if (!pattern.test(html)) {
    console.error(`Could not locate <script id="embedded-evidence" type="application/json"> in ${evidenceHtmlPath}`);
    process.exit(1);
  }

  // Prevent premature </script> closing tag injection inside embedded JSON
  const safeJson = JSON.stringify(evidence, null, 2).replace(/<\/script/gi, '<\\/script');
  const updated = html.replace(pattern, `$1\n${safeJson}\n  $2`);

  await writeFile(evidenceHtmlPath, updated, 'utf8');

  const checks = evidence.checks || {};
  const keys = Object.keys(checks);
  const passed = keys.filter((k) => checks[k] === true).length;
  console.log(`Embedded ${runJsonPath} into ${evidenceHtmlPath}`);
  if (keys.length > 0) {
    console.log(`  OS: ${evidence.os?.sysname || '?'} ${evidence.os?.release || '?'} (${evidence.os?.machine || '?'})`);
    console.log(`  Checks: ${passed}/${keys.length} passed (all_passed=${Boolean(evidence.all_passed)})`);
  } else {
    console.log(`  Status: ${evidence.status || 'unknown'}`);
  }
}

main().catch((err) => {
  console.error(err.message || err);
  process.exit(1);
});
