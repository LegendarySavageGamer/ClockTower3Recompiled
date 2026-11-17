# Releasing a version (GitHub + Quiver)

## One-time setup
1. Create a **public** GitHub repository, e.g. `LegendarySavageGamer/ClockTower3Recompiled`.
   If you pick another name, change `CT3_REPO_URL` in `launcher/src/version.h` and the URL in
   `.github/ISSUE_TEMPLATE/config.yml`.
2. In `G:\Clock-Tower-3`: `git init`, `git add .`, `git commit -m "Initial public source"`,
   then push. The `.gitignore` keeps the ISO, SLUS_206.33, `gen/`, Ghidra files, your saves and your
   personal artwork/music out of the repository — check `git status` before the first commit.
3. Quiver: open an issue at https://github.com/tgeorgiadis/quiver-launcher (or ask on their Discord)
   asking to add the project. Give them: repository URL, release asset filter `win-x64.zip`,
   executable `ClockTower3Recompiled.exe`. Quiver installs and updates from GitHub Releases.

## Every release
1. Raise the version in `launcher/src/version.h` (e.g. 1.4.0 -> 1.4.1) and add notes to `CHANGELOG.md`.
2. Run `BUILD_EVERYTHING.bat`. It produces `dist\ClockTower3Recompiled-<version>-win-x64.zip`
   and `dist\SHA256SUMS.txt`.
3. GitHub → Releases → *Draft a new release* → tag `v<version>` → title `Clock Tower 3 Recompiled <version>`
   → paste the changelog → attach the zip (and SHA256SUMS.txt) → Publish.
   Tick *Set as a pre-release* while it is early access if you want Quiver users to opt in.
4. Quiver picks up the new release automatically; players get the update, their saves and settings stay.

## Before you publish
`Runtime\ClockTower3.exe` contains code translated from Capcom's executable, and the runtime embeds the
Clock Tower 3 logo (icon and loading screen). Recompilation projects that publish builds accept that
risk; it is your decision. Replacing the logo with your own artwork removes the second part
(`ct3_recomp/ct3/runtime/res/`, then rebuild).
