# XnuPrelink

XNU kernelcache and `MH_FILESET` prelink emitter and ABI inspection toolkit for UniXNU.

- Supports dynamic 16 KiB (`0x4000`) and 4 KiB (`0x1000`) page-size segment layout, `MH_FILESET` collection rebasing, interior symbol addend binding (including `FairPlayIOKit` and AMFI), and pruning of unprelinked `IOKitPersonalities`.
- This peridot snapshot is based on UniXNU/XnuPrelink `0ac4483f0ae82dda136c6fb831e43ddeb7924c30` and keeps the D17AP iOS 27.0.1 `24A446` reviewed symbol fixture in `fixtures/fileset-d17ap-24A446-symbols.json`.

Build and interface details: [documentation](https://unixnu.com/drivers/xnu-prelink). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).
