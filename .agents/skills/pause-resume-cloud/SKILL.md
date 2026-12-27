---
name: pause-resume-cloud
description: Checkpoint work before a break, timeout, or wait for user input, and resume it later in any workspace (including cloud) from a durable checkpoint file; schedules an automation only when the environment supports it.
---

# Pause and Resume in Any Workspace

Use this skill when work must stop mid-way: the agent is taking a short break, time or turns are running out, or the agent needs user input before it can continue.

## Pause

1. **Write a durable checkpoint before stopping.** Create or update a checkpoint file in the workspace (for example `.freecode/checkpoints/<task>.md`, or `NOTES.md` if a checkpoint folder is not sensible). Include: the goal and current state; files changed so far; what was verified and what still needs verification; the exact next step; questions or decisions needed from the user; commands or tests to run next.
2. **Tell the user how to resume.** State the checkpoint path and the one-line trigger, for example: "Say 'resume' and I'll pick up from the checkpoint."
3. **Try to schedule a resume only if the environment supports automations.** If an automation tool is available, create a single one-shot `at` automation that prompts "Resume the paused task. Read the checkpoint, continue from the next step, and verify the result." with an `expires` cap. If automations are unavailable or the cloud workspace cannot schedule them, skip this without error and rely on manual resume. Never create an automation that resumes itself in an unbounded loop.

## Resume

1. **Read the checkpoint first.** Find the checkpoint file (ask the user only if several candidates exist) and load its goal, state, changed files, open questions, and next step.
2. **Inspect the current workspace.** Check that files listed in the checkpoint still match reality before editing.
3. **Continue from the exact next step.** Resolve open questions with the user if any are listed; otherwise proceed.
4. **Verify the result.** Run the relevant checks, tests, or builds and examine actual output.
5. **Update or remove the checkpoint.** Mark it complete, delete it, or write the next checkpoint if another pause is needed.
