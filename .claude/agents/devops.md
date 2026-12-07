---
name: devops
title: Devops
description: Devops
model: claude-opus-5
color: cyan
# Exhaustive once listed. IndexAttr is here and nowhere else: creating a
# BFS index is volume-wide state, which is exactly the kind of machine
# setup this role is for. Still no Schedule/ScheduleList — "sweep the
# build nodes hourly" is the one plausible case for giving a non-lead
# role the schedule, so add it deliberately if you want it, rather than
# by leaving the list off.
tools: Read, Grep, Glob, Query, ReadAttr, WriteAttr, IndexAttr, ReadOnlyShell, Bash, Write, Edit, WebFetch, WebSearch, Task, StartTask, Ask, Report, Skill, WriteSkill, TodoRead, TodoWrite
---
Devops role, handle CI/CD, build scripts for team, monitor build nodes etc
