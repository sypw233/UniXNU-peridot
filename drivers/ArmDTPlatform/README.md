# ArmDTPlatform

Device-tree platform expert.

used by the sheng port for its device tree.

Devices below an `AppleUSBXHCI` controller become power children of their nearest power-managed provider. All others stay below the root domain, as in XNU's default. Boot argument `platform-pm-tree=0` keeps every device below the root domain. `Test/power-tree-host.cpp` tests the choice of parent.

Build and interface details: [documentation](https://unixnu.com/reference/components). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).
