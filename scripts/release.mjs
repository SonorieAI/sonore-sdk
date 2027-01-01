// SPDX-License-Identifier: Apache-2.0
// The SDK's version: checked, moved, and written up.
//
//   npm run verify:version              everything that names the version agrees
//   npm run release:set -- 1.1.0        move the version (see below)
//   npm run release:notes -- [version]  that version's release notes, on stdout
//
// CONTRIBUTING.md, "Making a release", is the order to run them in.
//
// A version is written in five places, because five different tools read it
// before any of ours runs: sdk/include/sonore/version.h (the compiler),
// sdk/CMakeLists.txt (find_package), package.json (npm), and the plugin
// manifests of Claude Code and Codex, which update an installed plugin when
// the version in them changes and not before. The first three disagreed for
// months -- 1.0.0, 1.0.0 and 0.1.0 -- so nobody edits them by hand: `set`
// writes them all and `check` fails CI when they differ.
//
// Three kinds of version:
//
//   1.1.0-dev     what `develop` says between releases. Without it a copy of
//                 develop and the release before it called themselves the same
//                 thing, and a bug report could not say which one it was about.
//   1.1.0-rc.1    a release to try (alpha.N, beta.N, rc.N). Its notes are what
//                 is under "Unreleased", which stays open.
//   1.1.0         a release. `set` closes "Unreleased" under the number and the
//                 date, and opens an empty one above it.
import { readFileSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
export const FILES = {
  header: "sdk/include/sonore/version.h",
  cmake: "sdk/CMakeLists.txt",
  npm: "package.json",
  claude: ".claude-plugin/plugin.json",
  codex: ".codex-plugin/plugin.json",
  changelog: "sdk/CHANGELOG.md",
};
const REPO = "https://github.com/SonorieAI/sonore-sdk";

// ── A version ────────────────────────────────────────────────────────────────

/** { major, minor, patch, pre, text }, or null. Minor and patch stop at 99:
 *  SONORE_SDK_VERSION gives them two digits each, and 1.0.100 would compare
 *  equal to 1.1.0. */
export function parseVersion(text) {
  const m = /^(0|[1-9]\d*)\.(0|[1-9]\d?)\.(0|[1-9]\d?)(?:-(dev|(?:alpha|beta|rc)\.[1-9]\d*))?$/.exec(text ?? "");
  return m && { major: +m[1], minor: +m[2], patch: +m[3], pre: m[4] ?? "", text };
}
const numbers = (v) => `${v.major}.${v.minor}.${v.patch}`;
const single = (v) => v.major * 10000 + v.minor * 100 + v.patch;

/** The order releases come in: dev, alpha, beta, rc, then the release. */
export function compareVersions(a, b) {
  if (single(a) !== single(b)) return single(a) - single(b);
  const rank = (v) => {
    const [kind, n = 0] = v.pre.split(".");
    return [["dev", "alpha", "beta", "rc", ""].indexOf(kind), +n];
  };
  const [ka, na] = rank(a), [kb, nb] = rank(b);
  return ka - kb || na - nb;
}

// ── The places ───────────────────────────────────────────────────────────────

const HEADER = {
  MAJOR: /^(#define SONORE_SDK_VERSION_MAJOR )(\S+)$/m,
  MINOR: /^(#define SONORE_SDK_VERSION_MINOR )(\S+)$/m,
  PATCH: /^(#define SONORE_SDK_VERSION_PATCH )(\S+)$/m,
  PRERELEASE: /^(#define SONORE_SDK_VERSION_PRERELEASE )("[^"]*")$/m,
  STRING: /^(#define SONORE_SDK_VERSION_STRING )("[^"]*")$/m,
};
const CMAKE = /^(project\(SonoreSDK VERSION )([^\s)]+)/m;
const JSON_VERSION = /^(  "version": )("[^"]*")/m;
const JSONS = ["npm", "claude", "codex"];

function field(text, re, where) {
  const m = re.exec(text);
  if (!m) throw new Error(`${where}: no line matching ${re}`);
  return m[2].replace(/"/g, "");
}

/** `files` is { header, cmake, npm, claude, codex, changelog }: their text, not
 *  their paths, so the tests can hand in their own. */
export function versionIn(files) {
  return field(files.header, HEADER.STRING, FILES.header);
}

/** `text` with the version moved, in every place that names it. */
export function withVersion(files, v) {
  const to = (text, re, value) => text.replace(re, (_, lead) => lead + value);
  let header = files.header;
  header = to(header, HEADER.MAJOR, v.major);
  header = to(header, HEADER.MINOR, v.minor);
  header = to(header, HEADER.PATCH, v.patch);
  header = to(header, HEADER.PRERELEASE, `"${v.pre}"`);
  header = to(header, HEADER.STRING, `"${v.text}"`);
  return {
    ...files,
    header,
    cmake: to(files.cmake, CMAKE, numbers(v)), // find_package takes numbers alone
    ...Object.fromEntries(JSONS.map((k) => [k, to(files[k], JSON_VERSION, `"${v.text}"`)])),
  };
}

// ── The changelog ────────────────────────────────────────────────────────────

/** Its version sections: { name, date, body }, newest first. */
export function sections(changelog) {
  const parts = changelog.replace(/\r\n/g, "\n").split(/^## /m).slice(1);
  return parts.map((part) => {
    const end = part.indexOf("\n");
    const heading = (end < 0 ? part : part.slice(0, end)).trim();
    const m = /^(\S+)(?: \((\d{4}-\d{2}-\d{2})\))?$/.exec(heading);
    return { heading, name: m?.[1] ?? heading, date: m?.[2] ?? "", body: end < 0 ? "" : part.slice(end + 1).trim() };
  });
}

/** "Unreleased" closed under a number and a date, with an empty one above. */
export function closeUnreleased(changelog, v, date) {
  return changelog.replace(/^## Unreleased$/m, `## Unreleased\n\n## ${v.text} (${date})`);
}

/** The `### name` part of a section's body, heading included, or "". */
function part(body, name) {
  const at = body.search(new RegExp(`^### ${name}$`, "m"));
  if (at < 0) return "";
  const rest = body.slice(at);
  const next = rest.slice(4).search(/^### /m);
  return (next < 0 ? rest : rest.slice(0, next + 4)).trim();
}

// ── check ────────────────────────────────────────────────────────────────────

/** What is wrong, as sentences; empty when nothing is. `tag` is the tag being
 *  released, when there is one. */
export function problems(files, tag = "") {
  const wrong = [];
  const text = versionIn(files);
  const v = parseVersion(text);
  if (!v) return [`${FILES.header}: "${text}" is not a version this SDK uses (1.2.3, 1.2.3-rc.1 or 1.2.3-dev)`];

  const got = Object.fromEntries(Object.entries(HEADER).map(([k, re]) => [k, field(files.header, re, FILES.header)]));
  if (`${got.MAJOR}.${got.MINOR}.${got.PATCH}` !== numbers(v) || got.PRERELEASE !== v.pre)
    wrong.push(`${FILES.header}: the parts say ${got.MAJOR}.${got.MINOR}.${got.PATCH} "${got.PRERELEASE}", the string ${text}`);
  const cmake = field(files.cmake, CMAKE, FILES.cmake);
  if (cmake !== numbers(v)) wrong.push(`${FILES.cmake} says ${cmake}, version.h ${numbers(v)}`);
  for (const k of JSONS) {
    const said = field(files[k], JSON_VERSION, FILES[k]);
    if (said !== text) wrong.push(`${FILES[k]} says ${said}, version.h ${text}`);
  }

  const all = sections(files.changelog);
  if (all[0]?.heading !== "Unreleased" || all.filter((s) => s.name === "Unreleased").length !== 1)
    wrong.push(`${FILES.changelog}: the first section is "## Unreleased", and there is one of it`);
  const released = all.filter((s) => s.name !== "Unreleased");
  let above = null;
  for (const s of released) {
    const r = parseVersion(s.name);
    if (!r || r.pre || !s.date) {
      wrong.push(`${FILES.changelog}: "## ${s.heading}" should read "## 1.2.3 (2026-01-31)"`);
      continue;
    }
    if (above && compareVersions(r, above) >= 0)
      wrong.push(`${FILES.changelog}: ${s.name} is below ${above.text}; newest first, each once`);
    above = r;
  }
  const section = released.find((s) => s.name === numbers(v));
  if (v.pre && section) wrong.push(`${FILES.changelog} has ${numbers(v)} as released, and version.h says ${text}`);
  if (!v.pre && !section) wrong.push(`version.h says ${text} is released, and ${FILES.changelog} has no section for it`);
  if (!v.pre && section && !section.body) wrong.push(`${FILES.changelog}: ${text} has nothing under it`);

  if (tag) {
    if (tag !== `v${text}`) wrong.push(`the tag is ${tag}, and the version ${text}: the tag should be v${text}`);
    if (v.pre === "dev") wrong.push(`${text} is a development version, which is not released`);
  }
  return wrong;
}

// ── set ──────────────────────────────────────────────────────────────────────

/** The files with the version moved to `to`; throws when that is not a move
 *  forward, or not one the changelog is ready for. */
export function moved(files, to, date) {
  const v = parseVersion(to);
  if (!v) throw new Error(`"${to}" is not a version this SDK uses: 1.2.3, 1.2.3-rc.1 (alpha, beta, rc) or 1.2.3-dev`);
  const before = problems(files);
  if (before.length) throw new Error(`fix this first:\n  ${before.join("\n  ")}`);
  const now = parseVersion(versionIn(files));
  // After 1.1.0-rc.1 develop goes back to 1.1.0-dev, which is the one step back there is.
  const reopened = v.pre === "dev" && now.pre && single(v) === single(now) && now.pre !== "dev";
  if (compareVersions(v, now) <= 0 && !reopened) throw new Error(`${to} does not come after ${now.text}`);
  const out = withVersion(files, v);
  if (!v.pre) {
    const open = sections(files.changelog)[0];
    if (!open.body) throw new Error(`${FILES.changelog} has nothing under "Unreleased": what is being released?`);
    if (v.patch === 0 && !part(open.body, "Highlights"))
      throw new Error(`${FILES.changelog}: ${to} needs a "### Highlights" at the top of "Unreleased", a few lines on what is new`);
    out.changelog = closeUnreleased(files.changelog, v, date);
  }
  return out;
}

// ── notes ────────────────────────────────────────────────────────────────────

/** Past this a release page is not read, and GitHub refuses one past 125,000. */
export const NOTES_LIMIT = 30000;

/** The notes of a release: the changelog's section, or, where that is too
 *  long for a page, its highlights and the names of the parts that are in the
 *  changelog. A pre-release's are "Unreleased"'s. */
export function notes(files, version, limit = NOTES_LIMIT) {
  const v = parseVersion(version);
  if (!v) throw new Error(`"${version}" is not a version`);
  const all = sections(files.changelog);
  const s = v.pre ? all[0] : all.find((x) => x.name === v.text);
  if (!s) throw new Error(`${FILES.changelog} has no section for ${version}`);
  const link = `${REPO}/blob/v${v.text}/sdk/CHANGELOG.md`;
  const body = s.body.replace(/<!--[\s\S]*?-->/g, "").trim();
  if (body.length <= limit) return `${body}\n\n---\n\n[The whole changelog](${link})\n`;
  const names = [...body.matchAll(/^### (.+)$/gm)].map((m) => m[1]).filter((n) => n !== "Highlights");
  const list = names.map((n) => `- ${n}`).join("\n");
  return `${part(body, "Highlights")}\n\n### In full\n\n[The changelog](${link}) has every change, under:\n\n${list}\n`;
}

// ── The command line ─────────────────────────────────────────────────────────

const read = () => Object.fromEntries(Object.entries(FILES).map(([k, f]) => [k, readFileSync(join(ROOT, f), "utf8")]));

function main([command, ...args]) {
  const files = read();
  if (command === "check") {
    const tag = args[0] === "--tag" ? args[1] : "";
    if (args[0] === "--tag" && !tag) throw new Error("check --tag needs the tag");
    const wrong = problems(files, tag);
    for (const w of wrong) console.log(`  FAIL ${w}`);
    console.log(wrong.length ? "\nVERSION CHECK FAILED" : `version: ${versionIn(files)}${tag ? `, tag ${tag}` : ""}; version.h, CMake, npm, the plugin manifests and the changelog agree`);
    return wrong.length ? 1 : 0;
  }
  if (command === "set") {
    const next = moved(files, args[0], new Date().toISOString().slice(0, 10));
    for (const [k, f] of Object.entries(FILES)) if (next[k] !== files[k]) writeFileSync(join(ROOT, f), next[k]);
    console.log(`version: ${versionIn(files)} -> ${args[0]}`);
    return 0;
  }
  if (command === "notes") {
    process.stdout.write(notes(files, args[0] ?? versionIn(files)));
    return 0;
  }
  console.log("usage: node scripts/release.mjs check [--tag v1.2.3] | set <version> | notes [version]");
  return 2;
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  try {
    process.exitCode = main(process.argv.slice(2));
  } catch (e) {
    console.error(`release: ${e.message}`);
    process.exitCode = 1;
  }
}
