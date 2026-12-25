# Skills

A skill is a folder holding a `SKILL.md` (YAML frontmatter with `name` and
`description`, instructions in the body) in the open
[Agent Skills](https://agentskills.io) format.

```text
~/.agents/skills/<name>/SKILL.md           yours, every project
<dir>/.agents/skills/<name>/SKILL.md       the project's, from the repo root down to the cwd
```

A project skill overrides a user skill of the same name, and the nearest
directory wins within a project. `.claude/skills/` is not read; link it into
`~/.agents/skills/` if you want it.

Only each skill's name and description go into the prompt. When a task matches,
the model calls `load_skill` and gets the body as an ordinary tool result.
nevermore runs nothing on a skill's behalf: a script a skill mentions goes
through `run_command`. `/skills` lists what was found, where, and every
validation finding or refusal. With no skills, the menu and the `load_skill`
tool are absent.
