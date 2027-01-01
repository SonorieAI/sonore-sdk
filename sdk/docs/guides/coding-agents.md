# Coding agents

An agent working with a library it does not know rarely stops to say so. It
invents: a class name that sounds right, or a real class given a method from
another library. The SDK ships what an agent needs to check instead of guess, for
Claude Code, Codex, Cursor, Antigravity and any other that reads skills or speaks
MCP (the Model Context Protocol).

## What the agent gets

**A skill**, [`skills/sonore-sdk`](https://github.com/SonorieAI/sonore-sdk/blob/main/skills/sonore-sdk/SKILL.md),
in the [Agent Skills](https://agentskills.io) format. It puts the shape of a
plugin in the agent's context, the rules that cannot be guessed from the API, and
how to work: look a name up before writing it, start from a generated project,
and do not call a plugin done until its checks pass.

**An MCP server** that answers questions about the API. It runs on your computer,
only reads, and has no dependencies beyond [Node.js](https://nodejs.org).

| Tool | What it answers |
| --- | --- |
| `sonore_search` | Whether a class, function, alias or concept exists, and where. Words match in any order ("ladder filter" finds `LadderFilter`). An empty result means it does not exist. |
| `sonore_declaration` | The declaration of a class, function, alias or enum, with the comment that explains it. |
| `sonore_header` | What one header is for, its public types, and the include line. |
| `sonore_headers` | Every header, with a one-line purpose. |
| `sonore_example` | A complete working plugin, one file per call: effect, instrument, sidechain, aux outputs, MIDI output, sampler, flexible channels, reverb, native editor, or the player app. |
| `sonore_rules` | The shape of a plugin, which `process` signature takes what, latency reporting, and what is forbidden on the audio thread. |

**Two index files** for any other tool, in the [llmstxt.org](https://llmstxt.org)
convention: [`llms.txt`](https://github.com/SonorieAI/sonore-sdk/blob/main/llms.txt),
a map with one line per header, and
[`llms-full.txt`](https://github.com/SonorieAI/sonore-sdk/blob/main/llms-full.txt),
which adds every class and struct.

The skill and both files are generated from the headers, and the SDK's tests
check that the server finds every public type, so none of them describes an API
the code does not have.

## Claude Code

One plugin has the skill, the server and a copy of the SDK:

```
claude plugin marketplace add SonorieAI/sonore-sdk
claude plugin install sonore-sdk@sonorie
```

To have it follow each release, run `/plugin` in a session, open
**Marketplaces**, choose `sonorie` and turn auto-update on. By hand it is:

```
claude plugin marketplace update sonorie
claude plugin update sonore-sdk@sonorie
```

## Codex

```
codex plugin marketplace add SonorieAI/sonore-sdk
codex plugin add sonore-sdk@sonorie
```

Codex looks for a new release when it starts. By hand it is
`codex plugin marketplace upgrade sonorie`. `codex mcp list` shows the server.

## Cursor, Antigravity and other agents

Install the skill with `-a cursor` or `-a antigravity`:

```
npx skills add SonorieAI/sonore-sdk --skill sonore-sdk -a cursor -g
```

Without the `skills` command, copy `skills/sonore-sdk` into `~/.agents/skills/`
(Cursor) or `~/.gemini/config/skills/` (Antigravity).

Then clone the SDK and add the server to `~/.cursor/mcp.json` (Cursor) or
`~/.gemini/config/mcp_config.json` (Antigravity), merged with anything already
there, and restart the editor. Write the full path: JSON does not expand `$HOME`.
Any other MCP client takes the same entry:

```json
{
  "mcpServers": {
    "sonore-sdk": {
      "command": "node",
      "args": ["/path/to/sonore-sdk/scripts/mcp-server.mjs"]
    }
  }
}
```

After a release, `npx skills update sonore-sdk -g` updates the skill and
`git pull` in the clone the server.

## Which version it describes

Your project's. The server looks for the SDK your project builds with, in its
CMake cache, its `CMakeLists.txt` and its folders, and answers from that copy, so
a plugin newer than your project does not recommend a class your project lacks.
Where it finds none it answers from its own. Every answer ends with the version
and the folder it came from.

## Moving from the separate installs

The skill and the server used to be installed one by one. With the plugin in
place, remove those, or the agent has everything twice:

```
npx skills remove sonore-sdk -g
claude mcp remove --scope user sonore-sdk
codex mcp remove sonore-sdk
```
