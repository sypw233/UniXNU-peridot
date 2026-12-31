# DarwinBoot

UEFI XNU loader with packed RAM disk handoff support.

The Mach-O parser accepts arm64 and arm64e MH_EXECUTE kernels, including
the capability bits in the arm64e CPU subtype. XNU initializes pointer
authentication and applies its own chained fixups. For MH_FILESET, the loader checks the indexed headers, kernel entry,
segment coverage and permissions. It accepts a versioned arm64e v0 member
(0x80000002) inside a kernel collection (0xc0000002). This check only
establishes structural compatibility. It cannot verify the calling convention
of the embedded code or resolve missing kext imports.

UniXNU passes the selected boot entry's arguments to DarwinBoot, which copies
them into XNU's command line and prints `DARWINBOOT: command line:` before
handoff. The top green bar marks `DarwinEnter` before cache maintenance,
MMU shutdown and the branch to XNU. Follow the
[boot argument workflow](https://unixnu.com/xnu/boot-arguments#apply-arguments)
and [green-bar diagnosis](https://unixnu.com/guide/debugging#green-bar).

The memory handed to XNU is one window of `/chosen/darwinboot-memory-size` bytes (256 MiB by default). Without
further properties it is a single run of free memory. With `/chosen/darwinboot-memory-excluded`, a property of
empty 16-byte pairs, the window may span gaps between DRAM banks and memory the firmware keeps: the loader picks
the start with the most usable memory, allocates only the head (the loaded image plus the larger of 1/64 of the
window and 32 MiB for the tables XNU places behind it), and writes the ranges XNU must not use into the property
as ascending `(base, size)` pairs from the memory map that `ExitBootServices` accepts. Free and loader memory are
usable; boot services memory stays excluded. `boot_args.memSize` is the window and `memSizeActual` the usable
bytes. If the window has more excluded ranges than the property holds, neighbours with the least usable memory
between them are joined. The kernel must read the property: only an OS profile whose XNU carries that support
may request it. Before the hand-off every usable range leaves the data cache, as the single-run window does, so
the firmware must keep free memory mapped; excluded ranges are never touched. The parser accepts windows from
256 MiB to 16 GiB in 2 MiB steps. With 4 KiB pages XNU's bootstrap tables map at most 6 GiB, which bounds the
window in that mode; with 16 KiB pages the parser limit is 16 GiB, and the peridot high-bank layout targets a
10 GiB window. Dynamic high-bank sizing clamps to 16 GiB and falls back to the configured size when the high bank
has less than 1 GiB usable. The excluded-range hand-off has not run on hardware.

Host checks: `Test/test-memory-window.py` (window selection and the table on synthetic memory maps),
`Test/test-adt-window.py` (the device tree properties), `Test/test-kernel-parser.py`,
`Test/test-packed-ramdisk.py` and `Test/window-size.c`.

Build and interface details: [documentation](https://unixnu.com/reference/components).
Sources and dependencies: [catalog](https://unixnu.com/reference/components).

The optional `kernel.macho.vroot` sidecar carries up to 128 MiB of signed root
policies. The loader checks its envelope and supplies its physical range as
`/chosen/memory-map/RootPolicies`. XNU authenticates the policies using an owner
anchor compiled into the source storage runtime. This handoff is independent
of the Data RAM disk, GPU addon and Apple trust cache. The new handoff has not
yet been built or exercised.

## Resident fastboot mode

`fastbootdebug=1` keeps UEFI resident. DarwinBoot starts XNU on a secondary CPU
and serves the Qualcomm USB fastboot protocol from the boot CPU. The text menu
stays usable while that server runs: volume up/down selects, and the power key
confirms. The entries boot the kernel, page through the staged UEFI and kernel
logs, request the kernel stop, restart, or shut down. The same operations stay
available over USB through `fastboot oem run`, `oem log`, `oem stop` and
`get_staged`; the menu and the host may be used interchangeably. When the
kernel returns, the menu reappears with its result.
