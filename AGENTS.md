# Agent instructions

## Commit attribution

Every commit an AI agent writes, or substantially helps write, ends with a `Co-Authored-By` trailer. It names the model that did the work, with its version, and the harness that ran it. Workers that commit under a coordinator's brief do this too.

```text
Co-Authored-By: <model and version> (<harness>) <model vendor's address>
```

For example:

```text
Co-Authored-By: Claude Opus 5.6 (Claude Code) <noreply@anthropic.com>
Co-Authored-By: gpt-6.3-astra (Pi) <codex@openai.com>
```

- Name the model that actually ran, not the one you asked for.
- Use the model vendor's address, not the harness's: `noreply@anthropic.com` for Anthropic, `codex@openai.com` for OpenAI. For another vendor, use the address of its official GitHub account if it has one.
- If your harness adds its own trailer, replace it with one in this format. Don't add a second.
- A squash merge replaces the branch's commit messages, so its message carries one trailer for each model and harness that wrote them.
- Leave older commits as they are.
