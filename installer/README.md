# Mac installer for Proxmox VE on the M4 Mac mini

`build-installer` makes `out/PVE-Aurora-Installer.pkg`: Aurora's own Mac installer, changed to offer one system (the image from `../image`) on one Mac (the base M4 Mac mini, `apple,j773g`). The whole image is inside the package.

Private use only. Proxmox is a trademark of Proxmox Server Solutions GmbH; rename the app and the system before giving this to anyone. Neither Proxmox nor Aurora Silicon made or supports it.

## Build

Needs Xcode, about 12 GB of free disk and `../image/out`. It takes about 4 minutes and installs nothing on the Mac that builds it.

```sh
./build-installer
test/check-installer
```

## Install on the Mac mini

Before you start:

- Back up anything you need from the internal disk. The installer shrinks macOS there; it doesn't erase it.
- The internal macOS must be 27.2 or later. Start from the internal macOS, not from the external SSD: the installer refuses to run from an external disk. Then unplug the SSD.
- Connect the Ethernet cable, a display and a keyboard. The installer downloads Apple's own startup files from Apple, so it needs internet. The Proxmox image itself isn't downloaded.

Then:

1. Copy `PVE-Aurora-Installer.pkg` to the Mac mini and open it. It isn't signed by Apple, so macOS blocks it the first time: open System Settings > Privacy & Security and click **Open Anyway**.
2. The installer app opens by itself. Choose how much space Proxmox gets, check the summary, and install.
3. When it says "One restart to finish", shut down. Hold the power button (on the M4 mini it's underneath, at the back left corner) until "Loading startup options" appears, pick **Aurora Proxmox VE**, then **Finish Installation**, and sign in with your Mac password.
4. Proxmox starts and asks its first questions on the display. After that, its web page is at `https://<address>:8006`, shown on the display. Sign in as `root`.

To start macOS again, hold the power button at startup and pick it. If the display says "macOS needs to be reinstalled", don't reinstall: hold the power button until the Mac is off, then hold it again for the startup options.

## What differs from Aurora's installer

`src/` is Aurora's installer at a fixed commit (named in `build-installer`) plus `pve-aurora.patch`:

- its own name and identifiers, so it can sit beside the real Aurora Installer;
- a Proxmox VE entry, offered alone; no encryption, so the server can restart by itself;
- Aurora's install report is removed, and no Aurora server is contacted. The addresses that must exist in the files end in `.invalid`, which can't exist on the internet;
- the Recovery app keeps its name, "Aurora Installer", because the payload and the startup files refer to it by that name.

The catalog that says which Mac and which image are allowed is signed with a key made for each build and deleted right after signing. A package can therefore never be updated or widened; build a new one instead.

To change the source: edit `src/`, then

```sh
git -C src add -A -N && git -C src diff --binary --full-index > pve-aurora.patch
```

## Tests

`test/check-installer` checks the finished app without running it: signatures and contents match, a simulated M4 Mac mini gets a valid plan, and other cases are refused.

Aurora's test suite, from `src/macOS`: `xcrun swift test` must pass except `SpaceSplitCardTests.testSpacePageRendersNoConfirmationCheckboxesInEitherFlavour`, which also fails without the patch on macOS 27.2. With `AURORA_FLAVOUR=pve AURORA_ENABLE_OMARCHY=0` the tests in `PVEDistributionTests` run too, and the tests that list every distribution fail because the list has one more.

On a real base M4 Mac mini: installed, started, restarted and recovered from a power cut on 23 December 2026 with the first package (Aurora kernel 7.3.0-35), with the fan control, the apt rule and the GPU support for virtual machines added by hand. Later packages, going back to macOS and removal are not tested there.
