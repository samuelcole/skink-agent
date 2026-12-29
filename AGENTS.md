# Agent instructions

## Design check

For a substantial change, trace a request before coding. In the plan, say who owns the state and policy, who calls whom and through which interface. Compare a simpler path, name code it could replace and choose a boundary test. For a new tool, for instance, test that a refusal stops dispatch. Skip extra ceremony for a local edit.

Try rough, reversible approaches, then discard or consolidate them before review. Even in a prototype, hold changes that guess intent or repair replies using keyword lists, semantic regexes or task-specific branches. Parsing a tool call's syntax is fine. Set aside unseen variants, preserve misses and compare the unassisted model with the full system, naming retries and fallbacks. Review both results without relaxing tests or scoring.

Route declared tools and explicitly learned behavior the same way for every publisher. Reject demo shortcuts, tool-name fingerprints, host-specific prompt hints and privileged defaults. Test generality with renamed tools and an unrelated site.

Before readiness, an independent reviewer traces the actual path across callers, agent and services, including companion heads. Check the combination again when landing related changes together. Passing tests don't excuse a material regression: two dispatch paths interpreting the same permission differently warrant a hold. Hand off the reviewed heads, evidence of harm, a simpler fix and the test or inspection that clears it. Recheck only the affected paths; escalate unresolved tradeoffs to the maintainer. Don't block on taste or line counts, require a new abstraction or accept a file split as proof the paths now agree.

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
