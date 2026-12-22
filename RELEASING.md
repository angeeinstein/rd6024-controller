# Releasing firmware

Every new firmware version is published on GitHub in two steps:

1. **Pre-release, by itself.** A pull request that changes the firmware raises the version. After it
   is merged and every check on `main` has passed, CI publishes the version as a **pre-release**.
2. **Full release, by hand.** Once the version is tested on the board, the owner turns the
   pre-release into a full release. Nothing is built again: it is the same file that was tested.

Only then does **Settings › Device & firmware › Check for updates** offer it. The device asks GitHub
for the latest release, and GitHub leaves pre-releases out of that answer. A device with **Offer
pre-releases** switched on (off by default) takes the highest version, pre-release or not.

Why two steps: passing checks do not prove that a version runs on the board. A version that crashes
while it starts is undone by the device itself (rollback), but one that crashes later is not, and then
the way back can be the USB cable.

---

## In the pull request

1. **Version:** raise the last number of `FIRMWARE_VERSION` in [`src/version.h`](src/version.h), e.g.
   `0.1.1` to `0.1.2`. The owner decides when one of the first two numbers goes up. Always three plain
   numbers: a "-beta" in it would mean building a second, untested file for the full release.
2. **Changelog:** add the section `## [0.1.2] - 2027-01-15` to [`CHANGELOG.md`](CHANGELOG.md) with the
   changes, and move whatever waits under `## [Unreleased]` into it. It becomes the release notes.

The CI job *firmware version* fails when something that goes into the firmware changed but the version
did not, when the version is lower than a released one, or when its changelog section is missing. To
check it yourself (the released versions are the git tags, so fetch those first):

```powershell
git fetch --tags origin main
```

```powershell
python tools/release.py check --base origin/main
```

A pull request that does not touch the firmware's files (`FIRMWARE_PATHS` in `tools/release.py`), such as
one with only documents, tests or tools, keeps the version and publishes nothing.

Merge the next version only after the last one is published (about 5 minutes). If several merges come
in quick succession, GitHub skips a run that is still waiting: that version is never published on its own,
and the next one contains it.

---

## Test the pre-release on the board

1. Switch the supply's output off.
2. In the web UI, open **Settings › Device & firmware**, switch on **Offer pre-releases** (once; the
   device remembers it), then **Check for updates** and **Install**.
3. Without that switch, or with a version older than 0.1.2 on the device: download
   `rd6024-controller-v0.1.2.bin` from the version marked **Pre-release** on
   <https://github.com/angeeinstein/rd6024-controller/releases> and upload it on the same page.
4. Test it: it starts, joins the Wi-Fi, reads the supply, and whatever the version changed works.

If it fails, leave it a pre-release and fix it in the next version. Until then, only devices with
**Offer pre-releases** on are offered it. To go back, upload the file of the
last good version the same way, or flash over USB.

## Make it a full release

On the release's page: **Edit** (the pencil), remove the tick at **Set as a pre-release**, tick **Set as
the latest release**, **Update release**. Or with the GitHub CLI:

```powershell
gh release edit v0.1.2 --prerelease=false --latest
```

Devices with an older version are offered it from then on. Nothing installs by itself: someone presses
*Install*.

---

## How the pieces fit

- `src/version.h` holds `FIRMWARE_NAME` (`rd6024-controller`) and `FIRMWARE_VERSION`.
- The CI job *firmware* builds the image. The last job, *publish*, runs only on `main` and only after
  all others passed. It runs `tools/release.py publish` on that image.
- The script checks that the image carries this version and the project token (`src/ota_token.h`;
  devices refuse images without it), then creates the tag `v<version>` and the pre-release with
  `rd6024-controller-v<version>.bin` attached.
- A version whose tag exists is never published again.
- The device asks `https://api.github.com/repos/angeeinstein/rd6024-controller/releases/latest` (with
  *Offer pre-releases* on: `releases?per_page=5`, the highest version of these), compares the version,
  and downloads the asset with exactly that name.
- A local build copies its image to `dist/` under the same name and publishes nothing.

## Fixing mistakes

- **Publishing failed** (GitHub was not reachable, for example): on GitHub open **Actions › CI › Run
  workflow** on `main`. The version is published as long as its tag does not exist.
- **A full release turns out to be bad:** make it a pre-release again (tick **Set as a pre-release**).
  Devices are then offered the full release before it. Those that already installed the bad one keep
  it until a higher version is released. Devices with *Offer pre-releases* on are still offered it, so
  release the fix soon.
- **Never reuse a version number:** a fix gets the next one.

## Troubleshooting: "Check for updates" finds nothing

| Message or symptom | Reason |
| --- | --- |
| "No release has been published yet." | There are only pre-releases so far and *Offer pre-releases* is off, or there is none at all. |
| It says the version is up to date | The latest full release is not higher than the device's version (Device page). |
| No file to install | The release lacks `rd6024-controller-v<version>.bin`; the name must match exactly. |
| "GitHub refused the request (rate limit?)" | GitHub allows 60 requests per hour without a login for one internet connection. Wait an hour. |
| Any connection error | The device has no internet: see the Wi-Fi page. |
