// SPDX-License-Identifier: Apache-2.0
// scripts/release.mjs, tried on files of its own: a release cut wrong is
// found by whoever installed it.
//
//   node --test scripts/release-test.mjs
import assert from "node:assert/strict";
import { test } from "node:test";
import { compareVersions, moved, notes, parseVersion, problems, sections, versionIn } from "./release.mjs";

const files = (version, changelog) => {
  const v = parseVersion(version);
  const json = `{\n  "name": "sonore-sdk",\n  "version": "${version}",\n  "private": true\n}\n`;
  return {
    header: `#define SONORE_SDK_VERSION_MAJOR ${v.major}\n#define SONORE_SDK_VERSION_MINOR ${v.minor}\n` +
            `#define SONORE_SDK_VERSION_PATCH ${v.patch}\n#define SONORE_SDK_VERSION_PRERELEASE "${v.pre}"\n` +
            `#define SONORE_SDK_VERSION_STRING "${version}"\n`,
    cmake: `# project(SonoreSDK VERSION in a comment)\nproject(SonoreSDK VERSION ${v.major}.${v.minor}.${v.patch} LANGUAGES CXX)\n`,
    npm: json,
    claude: json,
    codex: json,
    changelog,
  };
};
const open = "# Changelog\n\n## Unreleased\n\n### Highlights\n\n- Louder.\n\n### Fixed\n\n- A thing.\n";

test("a version is three numbers and at most one of our suffixes", () => {
  for (const good of ["1.0.0", "1.2.3-dev", "2.0.0-rc.1", "1.10.99", "0.1.0-alpha.12"]) assert.ok(parseVersion(good), good);
  for (const bad of ["1.0", "v1.0.0", "1.0.0-rc", "1.0.0-rc.0", "1.0.100", "01.0.0", "1.0.0 ", "1.0.0-foo.1", "", undefined])
    assert.equal(parseVersion(bad), null, String(bad));
});

test("they come in the order they are released", () => {
  const order = ["1.0.0-dev", "1.0.0-alpha.1", "1.0.0-beta.1", "1.0.0-rc.2", "1.0.0-rc.10", "1.0.0", "1.0.1-dev", "1.1.0", "2.0.0"].map(parseVersion);
  for (let i = 1; i < order.length; ++i) assert.ok(compareVersions(order[i - 1], order[i]) < 0, order[i].text);
});

test("a whole cycle: dev, candidate, dev again, release, next dev", () => {
  let f = files("1.0.0-dev", open);
  assert.deepEqual(problems(f), []);
  f = moved(f, "1.0.0-rc.1", "2026-01-02");
  assert.deepEqual(problems(f, "v1.0.0-rc.1"), []);
  assert.equal(sections(f.changelog).length, 1, "a candidate leaves Unreleased open");
  assert.match(notes(f, "1.0.0-rc.1"), /Louder[\s\S]*A thing[\s\S]*blob\/v1\.0\.0-rc\.1\//);
  f = moved(f, "1.0.0-dev", "2026-01-03");
  f = moved(f, "1.0.0", "2026-01-04");
  assert.deepEqual(problems(f, "v1.0.0"), []);
  assert.deepEqual(sections(f.changelog).map((s) => s.heading), ["Unreleased", "1.0.0 (2026-01-04)"]);
  assert.match(f.cmake, /^project\(SonoreSDK VERSION 1\.0\.0 LANGUAGES/m);
  assert.match(f.cmake, /VERSION in a comment/);
  assert.match(notes(f, "1.0.0"), /A thing/);
  f = moved(f, "1.1.0-dev", "2026-01-05");
  assert.deepEqual(problems(f), []);
  assert.equal(versionIn(f), "1.1.0-dev");
  assert.match(f.cmake, /VERSION 1\.1\.0 /);
  for (const k of ["npm", "claude", "codex"]) assert.match(f[k], /"version": "1\.1\.0-dev"/, k);
});

test("what set refuses", () => {
  const no = (f, to, why) => assert.throws(() => moved(f, to, "2026-01-02"), why);
  no(files("1.2.0-dev", open), "1.1.0", /does not come after/);
  no(files("1.2.0-dev", open), "1.2.0-dev", /does not come after/);
  no(files("1.2.0-dev", open), "1.2", /is not a version/);
  no(files("1.2.0-dev", "# Changelog\n\n## Unreleased\n"), "1.2.0", /nothing under/);
  no(files("1.2.0-dev", "# Changelog\n\n## Unreleased\n\n### Fixed\n\n- A.\n"), "1.2.0", /Highlights/);
  // a patch is fixes, and needs none
  const patch = "# Changelog\n\n## Unreleased\n\n### Fixed\n\n- A.\n\n## 1.2.0 (2026-01-01)\n\n- B.\n";
  assert.deepEqual(problems(moved(files("1.2.1-dev", patch), "1.2.1", "2026-01-02")), []);
  // a published version cannot be opened again
  const out = moved(files("1.0.0-dev", open), "1.0.0", "2026-01-02");
  no(out, "1.0.0-dev", /does not come after/);
});

test("what check finds", () => {
  const finds = (f, why, tag) => assert.match(problems(f, tag).join("\n"), why);
  const f = files("1.0.0-dev", open);
  finds({ ...f, npm: f.npm.replace("1.0.0-dev", "0.1.0") }, /package\.json says 0\.1\.0/);
  finds({ ...f, claude: f.claude.replace("1.0.0-dev", "0.1.0") }, /\.claude-plugin\/plugin\.json says 0\.1\.0/);
  finds({ ...f, codex: f.codex.replace("1.0.0-dev", "0.1.0") }, /\.codex-plugin\/plugin\.json says 0\.1\.0/);
  finds({ ...f, cmake: f.cmake.replace("VERSION 1.0.0", "VERSION 1.0.1") }, /CMakeLists\.txt says 1\.0\.1/);
  finds({ ...f, header: f.header.replace("MINOR 0", "MINOR 3") }, /the parts say 1\.3\.0/);
  finds({ ...f, header: f.header.replace('PRERELEASE "dev"', 'PRERELEASE ""') }, /the parts say/);
  finds(f, /not released/, "v1.0.0-dev");
  finds(f, /the tag should be/, "v1.0.0");
  finds(files("1.0.0", open), /no section for it/);
  finds(files("1.1.0-dev", open + "\n## 1.0.0\n\n- A.\n"), /should read/);
  finds(files("1.1.0-dev", open + "\n## 1.0.0 (2026-01-01)\n\n- A.\n\n## 1.0.1 (2026-01-02)\n\n- B.\n"), /newest first/);
  finds(files("1.0.0-dev", open + "\n## 1.0.0 (2026-01-01)\n\n- A.\n"), /as released/);
  finds(files("1.0.0-dev", "# Changelog\n"), /first section/);
});

test("notes too long for a page keep the highlights and name the rest", () => {
  const long = open.replace("- A thing.", ("- " + "x".repeat(98) + "\n").repeat(50));
  const text = notes(files("1.0.0-dev", long), "1.0.0-rc.1", 2000);
  assert.ok(text.length <= 2000, String(text.length));
  assert.match(text, /Louder/);
  assert.match(text, /changelog[\s\S]*- Fixed\n/);
});

test("a changelog with Windows line endings reads the same", () => {
  assert.deepEqual(problems(files("1.0.0-dev", open.replace(/\n/g, "\r\n"))), []);
});
