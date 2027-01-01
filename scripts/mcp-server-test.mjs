// SPDX-License-Identifier: Apache-2.0
// Which SDK scripts/mcp-server.mjs answers from, tried on projects of its own:
// an answer from the wrong version recommends a class the project does not have.
//
//   node --test scripts/mcp-server-test.mjs
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdirSync, mkdtempSync, readFileSync, rmSync, utimesSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { after, describe, test } from "node:test";
import { fileURLToPath } from "node:url";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const SERVER = join(ROOT, "scripts", "mcp-server.mjs");
const OWN = readFileSync(join(ROOT, "sdk/include/sonore/version.h"), "utf8").match(/VERSION_STRING "([^"]+)"/)[1];

const TEMP = mkdtempSync(join(tmpdir(), "sonore-mcp-"));
after(() => rmSync(TEMP, { recursive: true, force: true }));

const write = (base, files) => {
  for (const [name, text] of Object.entries(files)) {
    mkdirSync(dirname(join(base, name)), { recursive: true });
    writeFileSync(join(base, name), text);
  }
  return base;
};
const slashes = (p) => p.replace(/\\/g, "/"); // CMake writes them this way on Windows too

/** An SDK of one class, named after its version, as a checkout or an install. */
const sdk = (name, version, { installed = false } = {}) => {
  const inc = installed ? "include/sonore" : "sdk/include/sonore";
  return write(join(TEMP, name), {
    [`${inc}/audio.h`]: "// Sonore SDK: audio.\nnamespace sonore {\nstruct Block {\n};\n}\n",
    [`${inc}/version.h`]: `#define SONORE_SDK_VERSION_STRING "${version}"\n`,
    [`${inc}/only.h`]: `// Sonore SDK: this version's own.\r\nnamespace sonore {\r\nclass Only${version.replace(/\W/g, "_")} {\r\n};\r\n}\r\n`,
    ...(installed ? { "lib/cmake/SonoreSDK/SonoreSDKConfig.cmake": "" } : {
      "llms.txt": `# x\n\n## The shape of a plugin\n\nAs in ${version}.\n\n## Headers\n`,
      "sdk/examples/saturator/plugin.cpp": '#include "../../../secret.h"\n#include "../shared.h"\n#include "knob.h"\n// saturates\n',
      "sdk/examples/saturator/knob.h": "// a knob\n",
      "sdk/examples/shared.h": "// what the examples share\n",
      "secret.h": "// not part of the example\n",
    }),
  });
};
const project = (name, files = {}) => write(join(TEMP, name), { "CMakeLists.txt": "project(P)\n", ...files });

/** Calls answered by a server started the way a client starts one. */
function ask(calls, { cwd = TEMP, env = {}, flags = [] } = {}) {
  return new Promise((done, failed) => {
    const clean = { ...process.env, ...env };
    if (!("CLAUDE_PROJECT_DIR" in env)) delete clean.CLAUDE_PROJECT_DIR;
    const child = spawn(process.execPath, [SERVER, ...flags], { cwd, env: clean, stdio: ["pipe", "pipe", "inherit"] });
    let out = "";
    child.stdout.on("data", (d) => { out += d; });
    child.on("error", failed);
    child.on("close", () => done(out.trim().split("\n").slice(1).map((l) => JSON.parse(l).result)));
    const send = (id, method, params) => child.stdin.write(`${JSON.stringify({ jsonrpc: "2.0", id, method, params })}\n`);
    send(0, "initialize", { protocolVersion: "2025-06-18" });
    calls.forEach(([name, args], i) => send(i + 1, "tools/call", { name, arguments: args }));
    child.stdin.end();
  });
}
const textOf = (r) => r.content[0].text;
const search = (query, extra = {}) => ["sonore_search", { query, ...extra }];

/** That a server in `dir` answers from `version`, and from nothing else. */
async function answersFrom(version, dir, options = {}) {
  const only = `Only${version.replace(/\W/g, "_")}`;
  const [found, missing] = await ask([search(only), search("LadderFilter")], { cwd: dir, ...options });
  assert.match(textOf(found), new RegExp(`${only} .*only\\.h`));
  assert.ok(textOf(found).includes(`[Sonore SDK ${version}, the copy this project builds with, in `), textOf(found));
  assert.match(textOf(missing), /^Nothing in the SDK matches/);
}

describe("which SDK the server answers from", { concurrency: 4 }, () => {
test("the folder CMake configured the project with", async () => {
  const at = sdk("far-cache", "7.0.1");
  await answersFrom("7.0.1", project("cached", { "build/CMakeCache.txt": `A:BOOL=ON\nSonoreSDK_SOURCE_DIR:STATIC=${slashes(at)}/sdk\n` }));
});

test("the newest of several builds", async () => {
  const [a, b] = [sdk("far-old", "7.1.0"), sdk("far-new", "7.1.1")];
  const dir = project("builds", {
    "a/CMakeCache.txt": `SonoreSDK_SOURCE_DIR:STATIC=${slashes(a)}/sdk\n`,
    "b/CMakeCache.txt": `SonoreSDK_SOURCE_DIR:STATIC=${slashes(b)}/sdk\n`,
  });
  utimesSync(join(dir, "a/CMakeCache.txt"), new Date("2026-01-01"), new Date("2026-01-01"));
  await answersFrom("7.1.1", dir);
});

test("an installed SDK, whose examples and rules come from the server's copy", async () => {
  const at = sdk("prefix", "7.2.0", { installed: true });
  const dir = project("installed", { "build/CMakeCache.txt": `SonoreSDK_DIR:PATH=${slashes(at)}/lib/cmake/SonoreSDK\r\n` });
  await answersFrom("7.2.0", dir);
  for (const r of await ask([["sonore_rules", {}], ["sonore_example", {}]], { cwd: dir })) {
    assert.ok(textOf(r).startsWith(`(Not in the SDK named below, which is an install; this is from ${OWN}.)`), textOf(r).slice(0, 200));
  }
});

test("what CMakeLists.txt names, before the first configure", async () => {
  const at = sdk("far-named", "7.3.0");
  await answersFrom("7.3.0", project("named", { "CMakeLists.txt": `# set(SONORE_SDK_SOURCE "/nowhere")\nset(SONORE_SDK_SOURCE "${slashes(at)}/sdk" CACHE PATH "x")\n` }));
  sdk("relative/deps/of/mine/sonore", "7.3.1"); // deeper than the folders are searched
  await answersFrom("7.3.1", project("relative", { "CMakeLists.txt": "add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/deps/of/mine/sonore/sdk s)\n" }));
});

test("a copy in the project's folders, and a project inside a checkout", async () => {
  sdk("submodule/libs/sonore-sdk", "7.4.0");
  await answersFrom("7.4.0", project("submodule"));
  sdk("checkout", "7.4.1");
  await answersFrom("7.4.1", project("checkout/MyFilter"));
});

test("Claude Code's project folder wins over the one the server starts in", async () => {
  sdk("claude/sonore-sdk", "7.5.0");
  await answersFrom("7.5.0", TEMP, { env: { CLAUDE_PROJECT_DIR: project("claude") } });
});

test("the project argument, and a client that does not say where it is", async () => {
  sdk("told/sonore-sdk", "7.6.0");
  const dir = project("told");
  const [own, told, wrong] = await ask(
    [search("LadderFilter"), search("Only7_6_0", { project: dir }), search("Only7_6_0", { project: "told" })],
    { cwd: ROOT, flags: ["--project-unknown"] });
  assert.match(textOf(own), /LadderFilter/);
  assert.match(textOf(own), new RegExp(`\\[Sonore SDK ${OWN.replace(/\./g, "\\.")}, the copy this server came with\\. .*"project"`));
  assert.match(textOf(told), /Sonore SDK 7\.6\.0, the copy this project builds with/);
  assert.equal(wrong.isError, true);
  assert.match(textOf(wrong), /full path/);
});

test("a project without an SDK is answered from the server's own, and told so", async () => {
  const dir = project("none");
  const [r] = await ask([search("LadderFilter")], { cwd: dir });
  assert.match(textOf(r), /LadderFilter/);
  assert.ok(textOf(r).includes(`Sonore SDK ${OWN}, the copy this server came with: no SDK was found in`), textOf(r));
});

test("an example never reads outside its folder", async () => {
  const dir = sdk("example", "7.7.0");
  const [main, knob, secret, shared] = await ask(
    [["sonore_example", {}], ["sonore_example", { file: "knob.h" }], ["sonore_example", { file: "../../../secret.h" }],
     ["sonore_example", { file: "../shared.h" }]], { cwd: dir });
  assert.match(textOf(main), /saturates/);
  assert.match(textOf(knob), /a knob/);
  assert.equal(secret.isError, true);
  assert.doesNotMatch(textOf(secret), /not part of the example/);
  assert.match(textOf(shared), /what the examples share/);
});
});
