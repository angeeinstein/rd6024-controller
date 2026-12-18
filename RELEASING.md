# Releasing firmware

How to publish a new firmware version on GitHub, so devices can install it with
**Settings › Device & firmware › Check for updates**. The one-time setup is done once; after that a
release is "changelog, version, commit, push, `pio run -t release`".

The firmware is always built **locally** with PlatformIO. GitHub never builds a release (CI builds
every pull request only to check it, and never publishes). The release step uploads the binary you
built and creates the release entry.

How the pieces fit:

- `src/version.h` holds `FIRMWARE_NAME` (`rd6024-controller`) and `FIRMWARE_VERSION`.
- Every build copies the OTA image to `dist/rd6024-controller-v<version>.bin` (`pkg_firmware.py`).
- A release is tagged `v<version>` and has exactly that file attached.
- The device asks `https://api.github.com/repos/angeeinstein/rd6024-controller/releases/latest`,
  compares the version, and downloads the asset named `rd6024-controller-v<version>.bin`. A release
  without that file is shown as "no file to install".
- Every image carries the project token (`src/ota_token.h`); the device refuses images without it.

---

## One-time setup

Until this is done, nothing changes: every build copies the firmware to `dist/` and the release
step is skipped. Building, USB flashing and uploading an update in the web UI need no GitHub
account.

### 1. Install the GitHub CLI (`gh`)

In PowerShell:

```powershell
winget install GitHub.cli
```

(or from <https://cli.github.com/>). **Open a new terminal** so `gh` is on the PATH, then:

```powershell
gh --version
```

### 2. Log in

```powershell
gh auth login
```

| Prompt | Choose |
| --- | --- |
| What account do you want to log into? | **GitHub.com** |
| Preferred protocol for Git operations? | **HTTPS** |
| Authenticate Git with your GitHub credentials? | **Yes** |
| How would you like to authenticate? | **Login with a web browser** |

It prints a one-time code and opens the browser. Paste the code and authorize. The credential is
stored in the Windows Credential Manager; **no token goes into the repository**.

### 3. Check that it points at this repository

From the project folder:

```powershell
gh auth status          # logged in to github.com
gh repo view            # shows angeeinstein/rd6024-controller
gh release list         # lists the releases (none at first)
```

Releases need no switch on GitHub: the first `gh release create` creates the first release.

---

## Publishing a version

Day to day you build and flash (USB or the web UI's upload) as often as you like at the same
version; nothing is published. To release, for example, `0.2.0`:

1. **Changelog:** in [`CHANGELOG.md`](CHANGELOG.md), move the notes from `## [Unreleased]` into a
   new section `## [0.2.0] - 2027-01-15`. This section becomes the release notes.
2. **Version:** set `FIRMWARE_VERSION` to `"0.2.0"` in [`src/version.h`](src/version.h). Bump it
   only for a release (CLAUDE.md). Versions are semantic: `MAJOR.MINOR.PATCH`; a pre-release such
   as `0.2.0-rc1` counts as older than `0.2.0`.
3. **Commit and push** (through a pull request, CLAUDE.md). The release tag points at the pushed
   commit, and the clean-tree check makes sure the published `.bin` matches committed source.
4. **Publish** on the commit that is on `main`:

   ```powershell
   pio run -e esp32s3 -t release
   ```

   or in the PlatformIO sidebar: *Project Tasks › esp32s3 › Custom › Publish release*.

This runs `gh release create v0.2.0 dist/rd6024-controller-v0.2.0.bin --title v0.2.0` with the
`[0.2.0]` changelog section as the notes. If a check fails, it says why and does nothing else.

> **Why a separate task?** A release also happens on its own after any build that recompiles
> `firmware.bin` when every check passes. A build where nothing changed does not recompile, so
> nothing fires. `-t release` always runs the checks, so it is the reliable way.

### When nothing is published (on purpose)

| Situation | What it says |
| --- | --- |
| Uncommitted changes | "working tree has uncommitted changes" |
| Commit not pushed | "its commit isn't pushed" |
| The version already has a release | "already has a release" (versions are immutable: bump the patch number for a fix) |
| `gh` missing or not logged in | a hint to install it or run `gh auth login` |
| Running in CI | "releases are published only from a local build" |

---

## Fixing mistakes

Delete a release you did not mean to publish, with its tag:

```powershell
gh release delete v0.2.0 --cleanup-tag --yes
```

Devices that already installed it keep it; publish a higher version to move them on.

---

## Troubleshooting: "Check for updates" finds nothing

| Check | How | Expected |
| --- | --- | --- |
| The release exists and is not a draft or pre-release | `gh release view v0.2.0` | shows the release |
| The asset name is exact | `gh release view v0.2.0` | `rd6024-controller-v0.2.0.bin` attached |
| The version is higher than the device's | the web UI's Device page | a higher number |
| The device reaches the internet | the web UI's Wi-Fi page | connected to a network with internet |

GitHub allows 60 unauthenticated API requests per hour per IP address. Several devices behind one
router that check often can hit that; the device then says "GitHub refused the request (rate
limit?)". Wait an hour.
