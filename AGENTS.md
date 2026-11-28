# Public source boundary

- This repository is public. Never copy, sync, commit, or publish the private
  `wifi-gpu/research/` directory or its contents here, including under another name.
- Bring changes from the private repository through reviewed, explicitly selected
  file snapshots. Exclude private research, operational logs, and experimental
  archives. Do not merge or rebase private Git history, mirror the private
  repository, or push its branches or tags to this remote.
- Before pushing, check the staged files and every commit being pushed for private
  research. Removing files from the latest commit does not remove older copies.
- Keep `/research/` in `.gitignore`. Ignore rules do not protect against already
  tracked files, forced additions, merges, or cherry-picks, so review remains
  necessary. Do not bypass the ignore rule to import private material.

# Release quality

- Resolve local code-quality warnings, including excessive function complexity,
  before release. Run `scripts/check-complexity.py` before pushing.
- Releases require passing builds, tests, sanitizer, security and complexity
  checks. SonarCloud is not a CI, merge or release requirement.

# Linux development environment

- On Windows, prefer WSL Containers (`wslc.exe`) for local Linux builds, tests, and isolated Linux tooling. Use this in place of a long-lived WSL distribution or Docker Desktop for these tasks.
- Use native Windows tooling for Windows builds and tests. Keep hardware-dependent validation on a supported target host when the required GPU or runtime is unavailable in local containers.
- If `wslc` is unavailable, fall back to an existing WSL distribution and mention the fallback. Also allow a fallback when explicitly requested or when a concrete `wslc` limitation prevents the task; explain the limitation.
- This preference covers local development and testing. It does not authorize publishing container images or changing deployment or release workflows.
