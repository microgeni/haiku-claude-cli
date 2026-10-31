---
name: resolve-shadowed-skill-copies
description: Resolve project/user skill copies sharing the same name
---

# Resolve shadowed skill copies

## When to use

- Two copies of one skill exist: `.claude/skills/<name>/` in a repo and
  `~/config/settings/claude-cli/skills/<name>/` in the user library.
- A skill seems to behave differently inside one repo than elsewhere.
- Before committing skills produced by the post-turn skill review. It always
  writes project-local, so every general lesson it records about a skill that
  already exists upstream creates a shadow.

Why this matters: on a name collision the **project copy wins** (loaders keep
the last of each name). A project-local shadow therefore replaces a general
procedure for that one repo, silently. Both copies are valid and pass every
check, so nothing fails — the divergence is only ever found by looking.

## 1. Sweep ALL names, not just the one you were told about

```sh
for d in .claude/skills/*/; do n=$(basename "$d");
  [ -d "$HOME/config/settings/claude-cli/skills/$n" ] && echo "COLLISION: $n"
done; echo "(none listed = clean)"
```

This is the step that pays. Checking only the reported duplicate hides the
rest; a sweep routinely turns up a second collision nobody had noticed.

## 2. Diff each pair and identify the superset

```sh
N=<name>
P=.claude/skills/$N/SKILL.md
U=$HOME/config/settings/claude-cli/skills/$N/SKILL.md
wc -c "$P" "$U"; stat -c '%y %n' "$P" "$U"; diff "$U" "$P"
```

Typically the newer project copy is a strict superset: the review rewrote a
general skill with fresh lessons. If both sides hold unique content, merge by
hand — never discard a side you have not read.

## 3. Decide locality from content, not location

```sh
grep -nE 'src/|this project|[a-z_]+::|\.cpp' "$P"
```

- Body names this repo's internals or architecture → genuinely
  project-specific. **Keep it local.**
- Body is general (OS tooling, git, a debugging technique) → **belongs
  upstream.**

A high match count is a hint, not proof; read the hits. One explicit "this
project keeps …" sentence about local architecture settles it as local, even
if the surrounding technique sounds general.

## 4. Back up before overwriting upstream

The user library is **not** a git repo. There is no restore, and the backup is
the only copy of the text you are about to replace.

```sh
cp "$U" /tmp/$N-user-backup.md && wc -c /tmp/$N-user-backup.md
```

## 5. Fold upstream and verify

```sh
cp "$P" "$U"
diff "$P" "$U" && echo "identical OK"
awk '/^description:/{d=$0; sub(/^description: /,"",d); print "desc chars: " length(d)}' "$U"
file -b "$U"
```

The description must be **≤ 60 chars** and the type must be UTF-8 text. Check
it on the way through: a shadow often conceals an over-long description
upstream, which is paid for in the cached prefix of every future session.

## 6. Delete the project copy, then re-sweep

```sh
rm -rf .claude/skills/$N
```

Re-run step 1 and expect no collisions. Deleting is safe only after step 5
verified the content landed upstream.

## 7. Validate what remains, then commit skills alone

```sh
for f in .claude/skills/*/SKILL.md; do
  awk -v F="$f" '/^name:/{print F": "$0}
    /^description:/{d=$0; sub(/^description: /,"",d);
      if (length(d)>60) print F": DESC OVER 60"}' "$f"
  grep -q '## When to use' "$f" || echo "$f: no When-to-use section"
  file -b "$f" | grep -q text || echo "$f: NOT TEXT — corrupt"
done
git add .claude/skills/ && git diff --cached --name-only
```

The staged list must contain skills and nothing else. Never fold a skills
change into a code commit.

State in the commit message which skills were moved upstream and why: that
move leaves no trace in this repo's history, so the commit is the only place a
later reader can learn the project copy was deliberately removed rather than
lost.
