# dandelion suspend and resume findings

The 7.1 device image previously selected deep suspend (`s2idle [deep]`). A
saved kernel console from the failed resume ends during suspend with no panic
trace. Boot firmware reported `androidboot.bootreason=lk_crash` on the next
boot.

On 2026-12-08, `pm_test=devices` completed once with deep selected and again
with s2idle selected. The FT8006S touchscreen ran its suspend and resume
callbacks in both cycles, and the system returned to userspace. Both cycles
logged a MUSB `ep3in` request warning. The s2idle run returned 0, kept the same
boot ID, and did not log CPU-online or DRM-vblank failures.

The subsequent `platform`, `processors`, and `core` PM test stages, run while
deep was selected, produced MediaTek DRM `flip_done` and vblank timeouts, DRM
atomic-helper warnings, and CPU1 through CPU7 failing to come online. The test
process logged suspend exit, then the phone rebooted before the serial port
returned. The saved test marker reached `core`. This implicates the deeper
platform and CPU power transitions. It does not isolate a single failing
callback. The `processors` and `core` stages have not been repeated with
s2idle selected.

The Windows checkout has an empty `kernel/linux` submodule directory. The WSL
project copy at `\\wsl.localhost\Ubuntu-26.04\home\a12bbb\AI_Project\Redmi_9A\silex-linux-dandelion`
contains the Linux 7.1 source on branch `dandelion-7.1`. Its submodule already
has unrelated local driver changes. The suspend note and rootfs overlay
changes are present in both project copies. The device tree default is updated
in the WSL copy. No PSCI or DRM driver source has been changed yet.

## Current device safeguard

`/etc/tmpfiles.d/dandelion-suspend.conf` selects `s2idle` as the default
`/sys/power/mem_sleep` mode. The systemd sleep policy also keeps suspend and
hibernation disabled. Both settings are installed by the rootfs overlay. The
live phone reports `[s2idle] deep`, and logind reports suspend unavailable.

This safeguards the current image while keeping the kernel on the shallower
path if suspend is enabled for diagnostics. Deep suspend remains unvalidated.
