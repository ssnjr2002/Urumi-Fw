// Swap README.md and CHANGELOG.md for copies whose repo links work on npm.
//
//   node scripts/npm-readme.mjs swap     (prepack)
//   node scripts/npm-readme.mjs restore  (postpack)
//
// npm shows the package root's README.md, and a link like ../docs/x.md
// leads nowhere there. swap keeps each original in .npm-readme/ and
// writes a copy whose links leave web/ as GitHub URLs pinned to the
// release's tag; restore puts the originals back.
//
// The originals wait in .npm-readme/, not beside the copies: npm packs
// every README* and CHANGELOG* in the root whatever "files" says.
import { existsSync, mkdirSync, readFileSync, renameSync, rmdirSync, writeFileSync } from 'node:fs';
import { dirname, join, posix } from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const pkg = JSON.parse(readFileSync(join(root, 'package.json'), 'utf8'));
const repo = pkg.repository.url.replace(/^git\+/, '').replace(/\.git$/, '');
const base = `${repo}/blob/v${pkg.version}/`;
const files = ['README.md', 'CHANGELOG.md'];
const keep = join(root, '.npm-readme');
const backup = (f) => join('.npm-readme', f);

// A relative link target, from web/, to a GitHub URL. Links that stay in
// web/ point at web/ in the repo too, since npm keeps only the package's
// files. Absolute URLs and in-page anchors are left as they are.
function rewrite(target) {
  if (/^[a-z]+:|^#/i.test(target)) return target;
  return base + posix.normalize(posix.join('web', target));
}

// On npm the reader installs the package; the repo's quick start is for
// working on it from a clone.
const quickStart = '## Quick start\n\nFrom `web/`:';
const npmStart =
  '## Install\n\n```sh\nnpm install urumi-host\n```\n\n' +
  '## Working on the library\n\nFrom `web/`, in a clone of the repository:';

function forNpm(f, text) {
  text = text.replace(/\r\n/g, '\n').replace(/\]\(([^)\s]+)\)/g, (_, t) => `](${rewrite(t)})`);
  if (f !== 'README.md') return text;
  if (!text.includes(quickStart)) {
    throw new Error('README.md: the Quick start this script renames has changed');
  }
  return text.replace(quickStart, npmStart);
}

const mode = process.argv[2];
if (mode === 'swap') {
  if (existsSync(keep)) {
    throw new Error('.npm-readme/ exists: run "node scripts/npm-readme.mjs restore" first');
  }
  mkdirSync(keep);
  for (const f of files) {
    const path = join(root, f);
    const text = readFileSync(path, 'utf8');
    renameSync(path, join(root, backup(f)));
    writeFileSync(path, forNpm(f, text));
  }
} else if (mode === 'restore') {
  for (const f of files) {
    if (existsSync(join(root, backup(f)))) renameSync(join(root, backup(f)), join(root, f));
  }
  if (existsSync(keep)) rmdirSync(keep);
} else {
  throw new Error('usage: node scripts/npm-readme.mjs swap|restore');
}
