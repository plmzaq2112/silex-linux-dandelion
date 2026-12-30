# dandelion suspend and resume findings

The 7.1 device image selected deep suspend (s2idle [deep]). The saved kernel console ends during suspend without a panic trace. The next boot reported androidboot.bootreason=lk_crash.

On 2026-12-08, pm_test=devices completed once with deep selected and again with s2idle selected. The FT8006S touchscreen ran its suspend and resume callbacks in both cycles. Both cycles logged a MUSB ep3in request warning. The s2idle run returned 0, kept the same boot ID, and showed no CPU-online or DRM-vblank errors.

The subsequent platform, processors, and core PM test stages, run while deep was selected, produced MediaTek DRM flip_done and vblank timeouts, DRM atomic-helper warnings, and CPU1 through CPU7 failing to come online. The phone rebooted after the marker reached core. The processors and core stages have not been repeated with s2idle selected. The evidence points to deeper platform and CPU power transitions, but does not isolate one failing callback.

The PSCI, CPU hotplug, and DRM resume source is available in kernel/linux. The DRM completion callback calls drm_mode_config_helper_resume(). The PSCI CPU boot path calls psci_ops.cpu_on() and waits for the secondary CPU to acknowledge startup.

## Current safeguard

The device tree passes mem_sleep_default=s2idle. The rootfs overlay selects s2idle in /sys/power/mem_sleep and keeps system suspend and hibernation disabled until the deeper resume path is repaired and validated.
