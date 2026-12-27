# RV3032-C7 audit corrections

Use one implementation prompt for the three outstanding items from the
[audit review](../../test/audit-coverage.md).

| Prompt | Scope |
|---|---|
| [01 · Protect ESYN and close F3 and D3](01_ESYN_AND_AUDIT_CORRECTIONS.md) | Driver guard, regression tests, HIL sequencing, cleanup timing constants and EEPROM documentation |

## Invocation

```text
Execute docs/prompts/01_ESYN_AND_AUDIT_CORRECTIONS.md in full on the current
branch. Read AGENTS.md first. Spawn the requested subagents, implement all
three corrections, independently audit the result, run the verification
gate, commit and push your work, and verify CI on the exact final commit.
```

Keep the prompt and index together. The repository excludes both from the
library package. Record execution evidence in the handoff.
