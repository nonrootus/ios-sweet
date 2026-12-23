#!/usr/bin/env bash
# Every patch must still reverse cleanly on the tree the build produced.
# Kept out of xnu.yml: a workflow step is limited to 21000 characters.
set -e
: "${GITHUB_WORKSPACE:?}"
# 0384 touches lines of many earlier patches (rodin_input.c, the file lists): every older patch is checked with
# 0384 taken back; it is put again and checked at the end.
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0419-rodin-cam-map.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0418-rodin-cam-frames-in-memory.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0417-rodin-cam-power.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0416-rodin-touch-spi-safemode-surface-rows.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0415-rodin-cam-i2c-vufs18-dma36.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0414-rodin-imu-keep-iomap.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0413-rodin-cam-imu-oled-dt2w-24bit-pan-fps-opt.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0412-rodin-fps-dvfsrc-chg3a-vib-photos.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0411-rodin-audio-s24le-etdm-fs1958.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0410-rodin-audio-hal-park-and-i2c6.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0409-rodin-audio-wallpapers-fps.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0408-rodin-opt-fb-dirty-mali-surf-touch-dvfs.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0407-rodin-apps-rpath-keychain-fsapfs-fbalign.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0406-rodin-disarm-pmic-selfwdt.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0405-rodin-charger-ichg-and-selfwdt-probe.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0404-rodin-wifi-coldboot-touch-fb-memfloor.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0403-rodin-wifi-timing-and-power.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0402-rodin-wifi-buckboost-mali-fixes.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0401-rodin-mali-fault-reset-and-wifi-init.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0400-rodin-power-dvfs-and-idle.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0399-rodin-mali-vm-multiplex-and-fault-fix.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0398-rodin-kernel-races-and-bugs.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0397-rodin-noexec-reason.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0396-rodin-noexec.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0395-rodin-top.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0394-rodin-battery-heat-by-degrees.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0393-rodin-idle-and-boot-cause.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0392-rodin-supply-and-gpu-recovery.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0391-rodin-screenshots-and-settings.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0390-rodin-apps-and-power.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0389-rodin-photos-service.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0388-rodin-photos-checkpoint.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0386-rodin-iokit-daemon-hold.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0387-rodin-gpu-load-and-dispatch.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0385-rodin-wifi-stays-connected.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0384-rodin-wifi-station.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0122-sweet-gmu-tcm-power-recheck.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0124-sweet-smmu-snapshot-probe.patch"
# 0139 supersedes 0125 HFI bytes and 0126 table helpers; exact cmp below.
# Later patches supersede memory/HFI sources; verify final contents.
grep -Fx 'iokit/Kernel/arm/sweet_gpu_memory.cpp                            optional iokitcpp' dxb/xnu/iokit/conf/files.arm64 > /dev/null
grep -Fx 'iokit/Kernel/arm/sweet_gpu_hfi_memory.cpp                        optional iokitcpp' dxb/xnu/iokit/conf/files.arm64 > /dev/null
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_gpu_memory_probe.cpp --exclude=iokit/conf/files.arm64 "$GITHUB_WORKSPACE/xnu/patches/0130-sweet-gpu-memory-probe.patch"
grep -Fx 'iokit/Kernel/arm/sweet_gpu_memory_probe.cpp                      optional iokitcpp' dxb/xnu/iokit/conf/files.arm64 > /dev/null
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0131-sweet-pmap-highmem-cache-sync.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_gpu_hfi_memory.cpp --exclude=iokit/Kernel/arm/sweet_gpu_hfi_memory.h --exclude=iokit/Kernel/arm/sweet_gpu_memory.cpp "$GITHUB_WORKSPACE/xnu/patches/0132-sweet-hfi-normal-nc-memory.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/conf/files --exclude=bsd/dev/sweet_smmu_context.c --exclude=bsd/dev/sweet_smmu_context.h "$GITHUB_WORKSPACE/xnu/patches/0133-sweet-smmu-context-lifetime.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/conf/files --exclude=bsd/dev/sweet_gpu_probe.c --exclude=bsd/dev/sweet_smmu_k6a.c --exclude=iokit/Kernel/arm/sweet_gpu_smmu_probe.cpp --exclude=iokit/conf/files.arm64 "$GITHUB_WORKSPACE/xnu/patches/0134-sweet-k6a-smmu-register-probe.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_smmu_context.c --exclude=bsd/dev/sweet_smmu_context.h "$GITHUB_WORKSPACE/xnu/patches/0135-sweet-smmu-preserve-fault-streams.patch"
# 0136 adapter is superseded by 0138; final source cmp below is exact.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_smmu_context.c --exclude=bsd/dev/sweet_smmu_context.h "$GITHUB_WORKSPACE/xnu/patches/0137-sweet-smmu-fault-type-check.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_smmu_context.c --exclude=bsd/dev/sweet_smmu_context.h --exclude=iokit/Kernel/arm/sweet_gpu_smmu_probe.cpp "$GITHUB_WORKSPACE/xnu/patches/0138-sweet-smmu-inactive-unmatched-teardown.patch"
# 0140 corrects the profile against Xiaomi's exact sweet_k6a tree.
git -C dxb/xnu apply --reverse --check --exclude=iokit/conf/files.arm64 --exclude=bsd/dev/sweet_gpu_hfi_table.c --exclude=bsd/dev/sweet_gpu_hfi_table.h --exclude=bsd/dev/sweet_gmu_layout.c --exclude=iokit/Kernel/arm/sweet_gmu_memory.cpp --exclude=iokit/Kernel/arm/sweet_gmu_memory.h --exclude=iokit/Kernel/arm/sweet_gpu_smmu_probe.cpp "$GITHUB_WORKSPACE/xnu/patches/0139-sweet-gmu-legacy-memory.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0140-sweet-k6a-stock-gmu-profile.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_hfi_transport.c --exclude=bsd/dev/sweet_hfi_transport.h "$GITHUB_WORKSPACE/xnu/patches/0141-sweet-hfi-stock-version-rx-request.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_rpmh.c "$GITHUB_WORKSPACE/xnu/patches/0142-sweet-command-db-snapshot.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET CMDDB: end bytes=' > /dev/null
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0143-sweet-gmu-execution-memory-latch.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_rpmh.c --exclude=bsd/conf/files "$GITHUB_WORKSPACE/xnu/patches/0144-sweet-rpmh-inventory-hfi-bandwidth.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F "SWEET TCS: end stable=" > /dev/null
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_rpmh.c --exclude=bsd/dev/sweet_gpu_probe.c "$GITHUB_WORKSPACE/xnu/patches/0145-sweet-gmu-bandwidth-handoff.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F "SWEET BCM: ACK complete;" > /dev/null
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_start.c --exclude=bsd/dev/sweet_gmu_start.h --exclude=bsd/dev/sweet_gmu_start_profile.h --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0146-sweet-gmu-first-cold-start.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_start.c --exclude=bsd/dev/sweet_gmu_start.h --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0147-sweet-cm3-config-readback.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0148-sweet-gmu-bus-cache-readback.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/conf/files --exclude=bsd/dev/sweet_gpu_probe.c --exclude=bsd/dev/sweet_gmu_postboot.c --exclude=bsd/dev/sweet_gmu_postboot.h --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0149-sweet-gmu-gx-hfi-start.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_postboot.c --exclude=bsd/dev/sweet_gmu_postboot.h --exclude=bsd/dev/sweet_hfi_transport.c --exclude=bsd/dev/sweet_hfi_transport.h --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0150-sweet-gmu-service-queue-health.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_postboot.c "$GITHUB_WORKSPACE/xnu/patches/0151-sweet-gmu-sptp-already-on.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_postboot.c "$GITHUB_WORKSPACE/xnu/patches/0152-sweet-gmu-ack-identity.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_board_profile.c --exclude=bsd/dev/sweet_gmu_board_profile.h --exclude=bsd/conf/files --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0153-sweet-gmu-configuration.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gmu_dcvs.c --exclude=bsd/dev/sweet_gmu_dcvs.h --exclude=bsd/conf/files --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0154-sweet-gmu-dcvs-request.patch"
#0156 supersedes all0155 hunks; exact sources verified below.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp --exclude=bsd/dev/sweet_gpu_probe.c --exclude=bsd/dev/sweet_smmu_context.h --exclude=bsd/dev/sweet_a618_address_space.c --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc --include=bsd/dev/sweet_smmu_context.c --include=bsd/dev/sweet_smmu_context.h "$GITHUB_WORKSPACE/xnu/patches/0156-sweet-a618-cold-context.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp --exclude=bsd/dev/sweet_gpu_probe.c "$GITHUB_WORKSPACE/xnu/patches/0157-sweet-a618-gpu-oob.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/conf/files --exclude=iokit/Kernel/arm/sweet_a618_cp_run.inc --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc --exclude=bsd/dev/sweet_gpu_probe.c "$GITHUB_WORKSPACE/xnu/patches/0158-sweet-a618-first-cp.patch"
# 0160 supersedes the sole 0159 target. Canonical bytes are checked below.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_a618_cp_run.inc "$GITHUB_WORKSPACE/xnu/patches/0160-sweet-a618-cx-traffic.patch"
# The exact preflight validates the CP and PAS source series in order.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gpu_probe.c --exclude=osfmk/arm64/sweet_a618_zap_reserve.inc "$GITHUB_WORKSPACE/xnu/patches/0167-sweet-a618-zap-reserve-probe.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_a618_cp_run.inc --exclude=iokit/Kernel/arm/sweet_a618_fill.inc --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc "$GITHUB_WORKSPACE/xnu/patches/0169-sweet-a618-combined-fill.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_gpu_probe.c --exclude=bsd/dev/sweet_a618_address_space.c --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp --exclude=iokit/Kernel/arm/sweet_a618_cp_run.inc --exclude=iokit/Kernel/arm/sweet_a618_fill.inc --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc "$GITHUB_WORKSPACE/xnu/patches/0170-sweet-a618-fill-buffer.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp --exclude=bsd/dev/sweet_gpu_probe.c --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc --exclude=iokit/Kernel/arm/sweet_a618_present.inc "$GITHUB_WORKSPACE/xnu/patches/0171-sweet-a618-iosurface-span.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_gpu_oob.inc "$GITHUB_WORKSPACE/xnu/patches/0172-sweet-a618-bounded-present.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_a618_address_space.c --exclude=bsd/dev/sweet_a618_render_pool.c --exclude=bsd/dev/sweet_a618_render_pool.h --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc --exclude=iokit/Kernel/arm/sweet_gpu_gmu_start.cpp "$GITHUB_WORKSPACE/xnu/patches/0173-sweet-a618-render-pool.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_render_ring.inc --exclude=iokit/Kernel/arm/sweet_a618_render_bridge.h --exclude=iokit/Kernel/arm/SweetAdreno.cpp --exclude=iokit/Kernel/arm/sweet_a618_renderer.inc --exclude=iokit/conf/files.arm64 "$GITHUB_WORKSPACE/xnu/patches/0174-sweet-a618-mesa-client.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/sweet_amfi.c "$GITHUB_WORKSPACE/xnu/patches/0175-sweet-backboardd-dyld-policy.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetSurface.cpp "$GITHUB_WORKSPACE/xnu/patches/0176-sweet-iosurface-refuse-empty-wrap.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0177-sweet-b3a8-framebuffer.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetSurface.cpp "$GITHUB_WORKSPACE/xnu/patches/0178-sweet-iosurface-plane-row-stride.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetAdreno.cpp --exclude=iokit/Kernel/arm/sweet_a618_renderer.inc "$GITHUB_WORKSPACE/xnu/patches/0179-sweet-gpu-bo-lifetime.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_usb.c --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0180-sweet-usb-console-and-b3a8-evidence.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c --exclude=bsd/vfs/vfs_syscalls.c "$GITHUB_WORKSPACE/xnu/patches/0181-sweet-renderer-ramdisk.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_renderer.inc --exclude=iokit/Kernel/arm/sweet_a618_render_bridge.h --exclude=bsd/dev/sweet_a618_render_pool.c --exclude=bsd/dev/sweet_a618_address_space.c --exclude=bsd/dev/sweet_a618_render_pool.h --exclude=iokit/Kernel/arm/SweetAdreno.cpp --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc "$GITHUB_WORKSPACE/xnu/patches/0182-sweet-a618-direct-panel.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0183-sweet-framebuffer-direct-frame.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetAdreno.cpp "$GITHUB_WORKSPACE/xnu/patches/0184-sweet-direct-frames-stay-on-panel.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetSurface.cpp "$GITHUB_WORKSPACE/xnu/patches/0185-sweet-iosurface-wrap-client.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetSurface.cpp "$GITHUB_WORKSPACE/xnu/patches/0186-sweet-iosurface-empty-picture-evidence.patch"
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetSurface.cpp "$GITHUB_WORKSPACE/xnu/patches/0187-sweet-iosurface-create-at-address.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c --exclude=bsd/vfs/vfs_syscalls.c "$GITHUB_WORKSPACE/xnu/patches/0188-sweet-promote-staged-apps.patch"
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0189-sweet-launchservices-store-once.patch"
# 0190: sweetgmudcvs=N picks GPU level N; levels 1..7 with stock bus levels.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0190-sweet-gpu-level-request.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET GMU DCVS: requested index=' > /dev/null
# 0191: OSM CPU frequency governor.
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0191-sweet-cpu-frequency-governor.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET CPUFREQ: loop speed' > /dev/null
# 0192: the AMFI policy answers the boot-arg state query (0x60).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/sweet_amfi.c "$GITHUB_WORKSPACE/xnu/patches/0192-sweet-amfi-bootarg-state.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET AMFI: boot-arg state query from' > /dev/null
# 0193: one more LaunchServices rebuild, for the extension points 0192 brings.
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0193-sweet-launchservices-store-extension-points.patch"
# 0194: the AppleMobileFileIntegrity IOKit service vouches for cdhashes; one more store rebuild.
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0194-sweet-amfi-iokit-service.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET AMFI: AppleMobileFileIntegrity service registered' > /dev/null
# 0195: 256 MiB render pool, panel GPU VA 0x58000000.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_a618_render_pool.h "$GITHUB_WORKSPACE/xnu/patches/0195-sweet-a618-render-pool-256m.patch"
# 0197: validate the combined patch, then restore the pre-0197 context for 0196 and 0132.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc "$GITHUB_WORKSPACE/xnu/patches/0197-sweet-iosurface-bound-icon-wrap-retry.patch"
surface_check=$(mktemp -d)
trap 'rm -rf -- "$surface_check"' EXIT
surface_file=iokit/Kernel/arm/SweetSurface.cpp
memory_file=iokit/Kernel/arm/sweet_gpu_memory.cpp
mkdir -p "$surface_check/$(dirname "$surface_file")"
cp "dxb/xnu/$surface_file" "$surface_check/$surface_file"
cp "dxb/xnu/$memory_file" "$surface_check/$memory_file"
git -C "$surface_check" apply --reverse --include="$surface_file" --include="$memory_file" "$GITHUB_WORKSPACE/xnu/patches/0197-sweet-iosurface-bound-icon-wrap-retry.patch"
git -C "$surface_check" apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0196-sweet-iosurface-icon-wrap-size.patch"
git -C "$surface_check" apply --reverse --check --include="$memory_file" "$GITHUB_WORKSPACE/xnu/patches/0132-sweet-hfi-normal-nc-memory.patch"

# 0198: the complete Mesa and EAGL replacement fits in the renderer RAM disk.
# 0331 changed 0198's limit (its only line).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0198-sweet-mesa-renderer-overlay.patch"
# 0199: the dark-mode preference set aside once (SpringBoard crashed in CoreImage GL).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0199-sweet-dark-mode-preference-aside.patch"
# 0200: SpringBoard starts with the renderer loader (CoreImage on the CPU).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/kern_exec.c --exclude=bsd/kern/sweet_amfi.c "$GITHUB_WORKSPACE/xnu/patches/0200-sweet-springboard-coreimage-cpu.patch"
# 0201: the accessibility preferences (Bold Text) set aside (SpringBoard crashed in CoreImage GL).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0201-sweet-accessibility-preference-aside.patch"
# 0202: the GPU is waited for by looking again at once, not by sleeping 1 ms.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/sweet_a618_render_ring.inc "$GITHUB_WORKSPACE/xnu/patches/0202-sweet-a618-fast-gpu-wait.patch"
# 0203: the thread that submits GPU work stays on an A76 core.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetAdreno.cpp "$GITHUB_WORKSPACE/xnu/patches/0203-sweet-a618-gpu-thread-on-a76.patch"
# 0204: MobileGestalt cache set aside once for the sRGB device tree.
# 0350 changed these files of 0204.
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/bsd_init.c "$GITHUB_WORKSPACE/xnu/patches/0204-sweet-mobilegestalt-cache-aside.patch"
# 0205: a full-screen BGRA layer the GPU already put on the panel is not copied again.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0205-sweet-framebuffer-bgra-direct-frame.patch"
# 0206: BGRA IOSurfaces read by the GPU in place (import window, TLB invalidation, cache cleaning).
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetAdreno.cpp --exclude=iokit/Kernel/arm/sweet_a618_mapping.inc "$GITHUB_WORKSPACE/xnu/patches/0206-sweet-a618-iosurface-zero-copy.patch"
# 0207: the import window tables come in two allocations of 128 pages.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0207-sweet-a618-import-tables-in-halves.patch"
# 0208: GPU buffers from wired system memory in the GPU window; the pinned pool is the fallback.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetAdreno.cpp "$GITHUB_WORKSPACE/xnu/patches/0208-sweet-a618-system-memory-buffers.patch"
# 0209: CPU idle (WFI) after the GPU is up when wfi != 0.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0209-sweet-cpu-idle-after-gpu.patch"
# 0210: no L1 clean+invalidate before every idle WFI.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0210-sweet-idle-without-l1-flush.patch"
# 0211: sweetusb=4, the USB console beside an RNDIS network function.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_usb.c "$GITHUB_WORKSPACE/xnu/patches/0211-sweet-usb-console-and-rndis.patch"
# 0212: the GPU bring-up accepts wfi=1 too (jtag=1 still keeps CPU idle off until bsd_init).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0212-sweet-gpu-bringup-accepts-wfi.patch"
# 0213: no kernel loader in SpringBoard; DYLD variables for every launchd child (tweaks).
# kern_exec.c left out: 0381 rewrote 0213's sweetsbloader lines (its own check is below).
git -C dxb/xnu apply --reverse --check --exclude=bsd/kern/kern_exec.c "$GITHUB_WORKSPACE/xnu/patches/0213-sweet-jailbreak-tweak-injection.patch"
# 0214: the GPU runtime health check no longer requires CPU idle off.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0214-sweet-gpu-runtime-allows-cpu-idle.patch"
# 0215: asynchronous GPU submission with fences and deferred buffer release.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0215-sweet-a618-async-submit.patch"
# 0216: RNDIS first in the sweetusb=4 composite device (Windows RNDIS starts).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_usb.c "$GITHUB_WORKSPACE/xnu/patches/0216-sweet-usb-rndis-first.patch"
# 0217: GPU submitting threads alternate between A76 cores 7 and 6.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0217-sweet-gpu-threads-on-both-a76.patch"
# 0218: RNDIS answers never a whole number of EP0 packets (no ZLP needed).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/sweet_usb.c "$GITHUB_WORKSPACE/xnu/patches/0218-sweet-usb-rndis-no-zlp-answers.patch"
# 0219: the USB device survives a bus reset; RNDIS notifications and answers queued.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0219-sweet-usb-reset-and-rndis-queue.patch"
# 0300 (Poco X7 Pro rodin): whole 1125x2436 frame centered on a larger panel, sweetfb_keepon, ufslun.
# 0301 rewrote 0300's framebuffer hunks.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0300-rodin-display-keepon-ufs-lun.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: display off ignored (sweetfb_keepon=1)' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET UFS: ufslun=%u refused (LUNs 0-7 only)' > /dev/null
# 0301 (rodin): the frame stretched over the whole panel, MT6363 keys over SPMI (read only), touch diagnostics.
# 0302 rewrote 0301's rodin_input.c and 0365 changed its BGRA stretch loop.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0301-rodin-fill-screen-pmic-keys-touch-diag.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: panel larger than the frame: %ux%u stretched to %ux%u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN KEYS: TOPSTATUS %02x -> %02x' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: pin %u (%s) mode %u dir %s out %u in %u' > /dev/null
# 0302 (rodin): Goodix touch over SPI1 (VTP on), volume keys as volume, previous boot's log kept, previous panic printed.
# 0303 changed 0302's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0302-rodin-touch-keys-previous-log-panic.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: IC info %u bytes' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: VTP enable 0x%02x -> 0x%02x' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F "SWEET LOG: previous boot's log %s" > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F "SWEET PANIC: previous boot's panic log, %u bytes:" > /dev/null
# 0303 (rodin): touch chip select polarity as Linux (CS_POL set selects), both polarities and read prefixes tried.
# 0304 changed 0303's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0303-rodin-touch-cs-polarity.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: confirm (CS_POL %u selects' > /dev/null
# 0304 (rodin): touch diagnostics (firmware version, fw state, IRQ level, event heads).
# 0305 changed 0304's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0304-rodin-touch-diagnostics.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: IC info misc: cmd 0x%x' > /dev/null
# 0305 (rodin): touch sync byte cleared after every IRQ (Xiaomi goodix_9916r); bq28z610 gauge over I2C10 for SweetBattery.
# 0306 changed 0305's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0305-rodin-touch-sync-battery-gauge.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN BATTERY: %s clock gate' > /dev/null
# 0306 (rodin): touch probed by reading the version (no boot-option write), Android-style reset; MT6375 charger state logged.
# 0307 changed 0306's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0306-rodin-touch-no-confirm-reset-charger-log.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CHARGER: MT6375 vid' > /dev/null
# 0307 (rodin): THP touch: raw frames from the GT9916K, baseline, peaks and centroids in the kernel.
# 0308 changed 0307's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0307-rodin-touch-thp-frames.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: THP: %ux%u nodes' > /dev/null
# 0308 (rodin): THP frame dumps, IC info struct lengths; touches to iOS only with rodinthpreport=1.
# 0309 changed 0308's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0308-rodin-thp-frame-dumps.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN THP DUMP %u frame %u poll %u len %u' > /dev/null
# 0309 (rodin): THP node layout (offset, row stride, byte order, dumps) set by boot-args.
# 0310 changed 0309's rodin_input.c (and replaced its log line).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0309-rodin-thp-layout-bootargs.patch"
# 0310 (rodin): THP v17: mutual block 0x0a found in the frame, baseline per scan frequency, drive-line common mode removed.
# 0311 changed 0310's rodin_input.c (and its version line).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0310-rodin-thp-common-mode.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN THP MAP %u: residual per node' > /dev/null
# 0311 (rodin): THP v18: noise from untouched frames only, hysteresis, ghost peaks dropped.
# 0312 changed 0311's rodin_input.c (and its version line).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0311-rodin-thp-noise-hysteresis.patch"
# 0312 (rodin): Wi-Fi step 1, read-only (rodinwifidiag=1); THP v19: new touches debounced.
# 0313 changed 0312's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0312-rodin-wifi-diag-touch-debounce.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN THP v20: nodes %s %u, row stride %u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: SPM CONN_PWR_CON 0x%08x' > /dev/null
# 0313 (rodin): Wi-Fi RAM scan in 64 KiB windows, in a thread 15 s after boot (xnu19 panicked mapping 12 MiB).
# 0314 changed 0313's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0313-rodin-wifi-scan-windows.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: scanning the connsys EMI and the Wi-Fi DMA pool' > /dev/null
# 0314 (rodin): Wi-Fi step 2 (rodinwifion=1): PMIC common supplies, pinmux, conn_infra_on domain, bus protection, chip id.
# 0315 changed 0314's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0314-rodin-wifi-power-on.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: CONN_INFRA IP version 0x%08x (expected 0x%08x): %s' > /dev/null
# 0315 (rodin): Wi-Fi RAM scan samples one page per MiB, never unmapped (xnu21 panicked in ml_io_unmap).
# 0316 changed 0315's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0315-rodin-wifi-scan-samples.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'sampled pages (1 per MiB) hold data' > /dev/null
# 0316 (rodin): Wi-Fi step 2b: D-die configuration, A-die (MT6637) clock, reset and chip id over the RF SPI.
# 0317 changed 0316's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0316-rodin-wifi-adie-id.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: A-die chip id 0x%08x (err %d): %s' > /dev/null
# 0317 (rodin): Wi-Fi step 2c: A-die efuse/PART2, conn mode, sleep mode 3, AFE calibration, PLL, low-power setting (tables).
# 0318 changed 0317's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0317-rodin-wifi-conninfra-rest.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: conninfra power-on done (RC mode %d), %u failures: %s' > /dev/null
# 0318 (rodin): Wi-Fi step 3: MT6368 Wi-Fi supplies, WFSYS power-on, WF MCU out of reset, ROM done.
# 0319 changed 0318's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0318-rodin-wifi-wf-on.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: WF on: monitor flag 0x%08x, ROM code index 0x%08x: %s' > /dev/null
# 0319 (rodin): Wi-Fi connsys EMI remapping by ATF (SiP 0x534 op 70), kernel fallback.
# 0320 changed 0319's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0319-rodin-wifi-emi-remap.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: EMI remap by ATF -> 0x%llx' > /dev/null
# 0320 (rodin): Wi-Fi step 4: driver own, host WFDMA rings in the Wi-Fi DMA pool, INIT_CMD_ID_FW_IMAGE_START.
# 0321 changed 0320's rodin_input.c (and replaced its sent line).
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0320-rodin-wifi-fw-start.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: FW start: WFDMA on, GLO_CFG 0x%08x' > /dev/null
# 0321 (rodin): Wi-Fi step 4b: HIF reset release, 36-bit addressing, three kick tries with WFDMA state dumps.
# 0322 changed 0321's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0321-rodin-wifi-fw-start-tries.patch"
# 0322 (rodin): Wi-Fi WFDMA init in hal_pdma.c halWpdmaInitRing order (rings, prefetch, pointer reset, enable with chain mode).
# 0323 changed 0322's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0322-rodin-wifi-wfdma-linux-order.patch"
# 0323 (rodin): CPU frequency requests to the MCUPM cpufreq hardware (rodincpufreq=N %), battery-temperature guard.
# 0324 changed 0323's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0323-rodin-cpufreq.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CPUFREQ: %u %% (%s): %u / %u / %u MHz' > /dev/null
# 0324 (rodin): Wi-Fi HIF DMA scheduler (DMASHDL) init before the rings, WPDMA debug probe dump.
# 0325 changed 0324's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0324-rodin-wifi-dmashdl.patch"
# 0325 (rodin): Wi-Fi snapshot: WF MCU PC/LR log, ROM flag, PLE/PSE buffers, after ROM done and after the tries.
# 0326 changed 0325's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0325-rodin-wifi-snapshot.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: [%s] WF MCU PC %08x' > /dev/null
# 0326 (rodin): Wi-Fi WFDMA debug flags 0x100..0x131 (host and MCU side via the AP2WF remap), AXI master debug CRs.
# 0327 changed 0326's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0326-rodin-wifi-dbg-flags.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: %s WPDMA dbg %03x' > /dev/null
# 0327 (rodin): GPU step by step (rodingpu=N): GPUEB state, gpufreq IPI over its mailbox (shared memory, power), Mali ids.
# 0328 changed 0327's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0327-rodin-gpu-gpueb.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN GPU: IPI %u reply: %08x' > /dev/null
# 0328 (rodin): Mali CSF bring-up (rodingpu=4..7): reset, MFG1 power reset, ACE-Lite, L2 hash, L2 on, firmware + AS0, MCU boot, GLB ping.
# 0329 changed 0328's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0328-rodin-mali-csf-boot.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI: GLB_VERSION 0x%08x' > /dev/null
# 0329 (rodin): Mali step 8: a command stream group on AS1 with one queue, a first job storing two words.
# 0330 changed 0329's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0329-rodin-mali-first-job.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI: job %s after %u us' > /dev/null
# 0330 (rodin): RodinMaliGPU: panthor's DRM interface as an IOKit user client (BOs, VMs, groups, submit, sync objects).
# 0332 changed 0330's RodinMali.cpp.
# 0350 changed these files of 0330.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0330-rodin-mali-panthor-uapi.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: RodinMaliGPU up' > /dev/null
# 0331 (rodin): renderer RAM disk up to 64 MiB (Mesa 26.2.8 with panfrost is ~25 MiB).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0331-rodin-renderer-disk-64m.patch"
# 0332 (rodin): RodinMaliGPU fences (transfers carry pending signals), stall report, GPU page faults told.
# 0333 changed 0332's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0332-rodin-mali-fences-stall-report.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: %u pending sync signals: no room' > /dev/null
# 0333 (rodin): stall report with a CS status update, the stream around CMD_PTR, the sync word, the job's stream; a kick.
# 0334 changed 0333's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0333-rodin-mali-stall-status.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU:   sync word at 0x%llx' > /dev/null
# 0334 (rodin): GLB power-off/progress/idle timers (the firmware powers the cores itself), MCU status changes told.
# 0337 changed 0334's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0334-rodin-mali-glb-timers.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: timers (CNTFRQ %llu)' > /dev/null
# 0335 (rodin): CS_FAULT events logged and acknowledged, the queue sync object's error word logged.
# 0362 changed 0335's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0335-rodin-mali-cs-faults.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: group %u queue %u: CS_FAULT %08x' > /dev/null
# 0336 (rodin): event log (submits, jobs done, waits, transfers, signals, pending signals fired); the ring's
# FLUSH_CACHE2 uses LATEST_FLUSH_ID as of the submit.
# 0337 changed 0336's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0336-rodin-mali-event-log-flush-id.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: %llu us: submit group %u queue %u job %llu' > /dev/null
# 0337 (rodin): sync objects created SIGNALED signal point 0 only (the VM timeline's point 1 passed early);
# GPU memory dumps after chosen jobs (rodingpudump=VA:LEN,..., rodingpudumpjobs=mask).
# 0338 changed 0337's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0337-rodin-mali-sync-point0-dumps.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: dump group %u job %llu 0x%llx' > /dev/null
# 0338 (rodin): user BOs mapped at MEMATTR index 0 + outer shareable (kbase's coherent ACE-Lite memory),
# not 6 (the firmware's "shared" type): rodingpuattr=N picks the index, rodingpuwc=1 maps BOs write-combined.
# 0341 changed 0338's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0338-rodin-mali-coherent-user-memory.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: user BOs at MEMATTR index %u' > /dev/null
# 0339 (rodin): the queues' sync objects and rings uncached on the GPU side (panthor's way; cached, the
# GPU's sequence number writes stayed in its L2 under 0338).
# 0345 changed 0339's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0339-rodin-mali-uncached-syncs-ring.patch"
# 0340 (rodin): a new BO's zeros flushed out of the CPU cache (dirty lines were written back over the GPU's
# writes: xnu54's lost sequence number).
# 0357 changed these files of 0340.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0340-rodin-mali-bo-cache-flush.patch"
# 0341 (rodin): GPU caches flushed (GPU_COMMAND) before every job, whatever the flush ID; user BO mappings
# write-combined and GPU attribute index 6 by default (hakios-klimt's way).
# 0342 changed 0341's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0341-rodin-mali-flush-at-submit-wc.patch"
# 0342 (rodin): user BO mappings cached by default (the GPU snoops the CPU caches: write-combined left it
# reading stale lines of cacheable aliases); every BO of a client cleaned and invalidated in the CPU caches
# after a successful wait that follows a completed job (rodingpusync: 0 none, 1 that, 2 also before each job).
# 0344 changed 0342's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0342-rodin-mali-cpu-cache-sync.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: CPU caches of %u BOs' > /dev/null
# 0343 (rodin): an own DC CVAC/CIVAC loop by the physical aperture's address. Its reason was wrong: XNU's
# flush_dcache64/clean_dcache64 do the same on this kernel (see 0345).
# 0345 changed 0343's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0343-rodin-mali-real-dc-maintenance.patch"
# 0344 (rodin): the ring's flush before the CALL unconditional (flush ID 0), a second one after the
# program's stream, the VM's TLB flushed before each job (rodingpuflush bits 0-2, default 7).
# 0345 changed 0344's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0344-rodin-mali-unconditional-ring-flushes.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'ring flushes %u' > /dev/null
# 0345 (rodin): a queue's ring cleaned by physical segment (its 16 KiB pages need not be contiguous; xnu65 stopped
# at job 187, the first across 0x4000); rodingpuprobe=1: the GPU's own view of each stream's words in the log.
# 0346 changed 0345's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0345-rodin-mali-ring-clean-probe.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: probe job %llu' > /dev/null
# 0346 (rodin): a ring job takes whole 64-byte lines (the front end reads the ring by lines, ahead: a job that
# began inside a line lost its first instructions).
# 0347 changed 0346's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0346-rodin-mali-ring-lines.patch"
# 0347 (rodin): a ring job takes whole 256-byte windows (hakios-klimt's way); at least 32 tiler heap chunks
# (rodingpuchunks).
# 0362 changed 0347's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0347-rodin-mali-ring-windows-heap-chunks.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: tiler heap: %u chunks' > /dev/null
# 0348 (rodin): rodingpustats=1, every 5 s the count and time of Mesa's calls by selector and of the GPU cache
# flushes.
# 0349 changed 0348's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0348-rodin-mali-call-stats.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: calls in %llu ms' > /dev/null
# 0349 (rodin): a submission does not wait on the CPU for a point that a pending job of its queue signals
# (rodingpuorder, rodingpudepth); VM_BIND honours its operations' sync objects.
# 0351 changed these files of 0349.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0349-rodin-mali-submit-order-bind-syncs.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: submissions: %s' > /dev/null
# 0350 (rodin): the panel's timer runs against its period and the copy to the panel is timed in the log; with an
# sRGB device tree MobileGestalt's cache is set aside once more.
# 0363 changed 0350's SweetFramebuffer.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0350-rodin-panel-timer-srgb-cache.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'frames copied to the panel' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN: sRGB display' > /dev/null
# 0351 (rodin): the threads of backboardd that submit GPU work are bound to the fastest cores (rodingpubind).
# 0352 changed these files of 0351.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0351-rodin-mali-render-thread-cores.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'bound to core %u' > /dev/null
# 0352 (rodin): samples what the bound render thread does (rodinprof=1); shows the GPU's operating points and raises
# the GPU's clock only when asked (rodingpumhz=N), with a temperature guard.
# 0354 changed these files of 0352.
# 0372 changed 0352's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c --exclude=osfmk/arm/rtclock.c --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0352-rodin-render-thread-sampler-gpu-points.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN PROF: image 0x%llx' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN GPU: operating points' > /dev/null
# 0353 (rodin): waits for the GPU look every 20 us, then nap 100 us (rodingpuspin, rodingpunap), not 1 ms.
# 0357 changed these files of 0353.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0353-rodin-mali-short-waits.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: waits for the GPU' > /dev/null
# 0354 (rodin): the sampler (0352) on both bound threads, reported by any thread of their task.
# 0355 changed these files of 0354.
git -C dxb/xnu apply --reverse --check --exclude=osfmk/arm/rtclock.c "$GITHUB_WORKSPACE/xnu/patches/0354-rodin-sampler-both-threads.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN PROF: sampling thread %u' > /dev/null
# 0355 (rodin): the sampler also counts callers (kernel return addresses, the user LR).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0355-rodin-sampler-callers.patch"
# 0356 (rodin): mach message signatures with a keyed 64-bit hash instead of SHA-256 (no pointer authentication here).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0356-rodin-kmsg-signature-hash.patch"
# 0357 (rodin): an IOSurface as a buffer of RodinMaliGPU (request 0x7e).
# 0361 changed these files of 0357.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0357-rodin-mali-iosurface-buffers.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'bytes a row, at %u) is buffer %u' > /dev/null
# 0358 (rodin): IOAcceleratorES for Metal's discovery (rodinmetal=1), the plug-in on /sweet/lib.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0358-rodin-metal-accelerator.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN METAL: IOAcceleratorES up' > /dev/null
# 0359 (rodin): a submission that waited 5 s for a sync point names it.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0359-rodin-mali-submit-wait-told.patch"
# 0360 (rodin): a submission refused for a full queue reports the queue and the GPU.
# 0361 changed these files of 0360.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0360-rodin-mali-full-queue-told.patch"
# 0361 (rodin): a CSG priority of its own for every group (backboardd's highest); a full queue lists all groups.
# 0362 changed these files of 0361.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0361-rodin-mali-csg-priority.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'CSG priority %u' > /dev/null
# 0362 (rodin): the GPU's timestamps around each job, the DRAM's data rate, no default lock on the user client.
# 0363 changed these files of 0362.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0362-rodin-mali-job-times.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'nothing to do %llu us, odd' > /dev/null
# 0363 (rodin): the display shows a frame only when the GPU work submitted before its swap is done.
# 0364 changed 0363's SweetFramebuffer.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0363-rodin-display-waits-for-gpu.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'frame not drawn yet %u, swaps held %u' > /dev/null
# 0364 (rodin): one bounded recheck when no queued frame is ready and five-second display statistics.
# 0365 changed 0364's SweetFramebuffer.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0364-rodin-display-recheck.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: cadence %llu ms, copies %u' > /dev/null
# 0365 (rodin): read the overlay cadence before scheduling 120 Hz, group BGRA copies and measure swaps.
# 0370 changed 0365's SweetFramebuffer.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/SweetFramebuffer.cpp "$GITHUB_WORKSPACE/xnu/patches/0365-rodin-overlay-cadence-bgra.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: OVL0 highest row %u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'input %u swaps, grouped %u' > /dev/null
# 0366 groups completed jobs by their Panfrost framebuffer state.
# 0371 changed 0366's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0366-rodin-mali-pass-times.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: pass %u/%08x jobs %u ticks %llu' > /dev/null
# 0367 publishes both forms of the interval after the 120 Hz scan probe succeeds.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0367-rodin-display-refresh.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: IOMFBDisplayRefresh published %u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'backboardd requested IOMFBDisplayRefresh' > /dev/null
# 0368 (rodin): the touch tracker: a fast finger stays one, a lost frame is bridged, the chip is read at its own rate.
# 0369 changed 0368's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0368-rodin-touch-tracker.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F '%u frames/s, bridged %u, merged %u' > /dev/null
# 0369 (rodin): a weak contact on a long side is the hand that holds the phone.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0369-rodin-touch-holding-hand.patch"
# 0370 (rodin): the copy to the panel in step with the overlay's scan-out.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0370-rodin-scanout-step.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: scan-out: %u copies started at rows' > /dev/null
# 0371 (rodin): 2 MiB blocks in the GPU's page tables, big buffers in one piece.
# 0373 changed 0371's RodinMali.cpp.
git -C dxb/xnu apply --reverse --check --exclude=iokit/Kernel/arm/RodinMali.cpp "$GITHUB_WORKSPACE/xnu/patches/0371-rodin-mali-blocks.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F '2 MiB blocks: %u mapped, %u split' > /dev/null
# 0372 (rodin): the GPU's clock follows heat step by step and rests on a still screen.
# 0374 changed 0372's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0372-rodin-gpu-governor.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'clock: %u changes so far, %u rests' > /dev/null
# 0373 (rodin): the DRAM's speed asked of DVFSRC (rodindram=0: not).
# 0374 changed 0373's rodin_input.c.
git -C dxb/xnu apply --reverse --check --exclude=bsd/dev/rodin_input.c "$GITHUB_WORKSPACE/xnu/patches/0373-rodin-dram-speed.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN DRAM: DVFSRC started: %lld' > /dev/null
# 0374 (rodin): a ceiling for the DRAM's gear, lower on a still screen.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0374-rodin-dram-ceiling.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN DRAM: ceiling %08x; starting DVFSRC' > /dev/null
# 0375 (rodin): frames shown in their order, one a refresh.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0375-rodin-frames-in-order.patch"
# 0376 (rodin): the GPU's clock follows its load; the heat takes no more than needed.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0376-rodin-gpu-clock-by-load.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'the heat allows row %u, the load asks for %u' > /dev/null
# 0377 (rodin): Wi-Fi's start as HyperOS's own driver does it; the memory where LK put it.
# 0382 and 0383 rewrite some of 0377's and 0379's lines: those two are checked with 0383 and 0382 taken back, then put again.
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0383-rodin-torch-off-quiet.patch"
git -C dxb/xnu apply --reverse "$GITHUB_WORKSPACE/xnu/patches/0382-rodin-wifi-passive-scan.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0377-rodin-wifi-as-hyperos.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0379-rodin-torch.patch"
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0382-rodin-wifi-passive-scan.patch"
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0383-rodin-torch-off-quiet.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'THE WI-FI PROCESSOR ANSWERS' > /dev/null
# 0378 (rodin): the brightness slider (AppleARMBacklight, DCS 0x51 in the vertical blank).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0378-rodin-brightness.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN BL: AppleARMBacklight %s' > /dev/null
# 0379 (rodin): the flashlight (kern.rodin_torch). Its reversal is checked with 0377's.
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TORCH: level %d: %s' > /dev/null
# 0380 (rodin): the sign of a touch is known, not learned (no new string).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0380-rodin-touch-sign.patch"
# 0381 (sweet): SpringBoard's renderer loader by default, at the end of ElleKit's DYLD_INSERT_LIBRARIES.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0381-sweet-springboard-loader-after-ellekit.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F "SpringBoard's DYLD_INSERT_LIBRARIES gets the renderer loader at its end" > /dev/null
# 0382 (rodin): a passive Wi-Fi scan, the networks to the log.
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0382-rodin-wifi-passive-scan.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: SCAN %s: %u networks heard' > /dev/null
# 0383 (rodin): the flashlight's off leaves an unpowered chip alone (no new string).
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0383-rodin-torch-off-quiet.patch"
# 0384 (rodin): Wi-Fi in iOS: the station (scan, WPA2 join, data) behind the Nord 2 iOS Wi-Fi layer.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0384-rodin-wifi-station.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0384-rodin-wifi-station.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI STA: CONNECTED; the interface is up (%d)' > /dev/null
# 0385 (rodin): Wi-Fi stays connected (0x16 BSS connected, 0x05 awake); WPA2 state kept after authorization.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0385-rodin-wifi-stays-connected.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0385-rodin-wifi-stays-connected.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI STA: firmware told: connected (DTIM %u, AID %u, beacon %u TU), awake' > /dev/null
# 0386 (rodin) balances the IOKit daemon hold for the built-in driver configuration.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0386-rodin-iokit-daemon-hold.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0386-rodin-iokit-daemon-hold.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN IOKIT: no daemon hold on the service root' > /dev/null

# 0387 (rodin) measures GPU load and dispatches command groups.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0387-rodin-gpu-load-and-dispatch.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0387-rodin-gpu-load-and-dispatch.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: group scheduling %d, load tracking always on' > /dev/null

# 0388 limits a synchronous wait in checkpointd during Photos startup.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0388-rodin-photos-checkpoint.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0388-rodin-photos-checkpoint.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN PHOTOS: checkpointd request %d, 750 ms per wait' > /dev/null

# 0389 provides Photos service accounting for the two built-in clients.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0389-rodin-photos-service.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0389-rodin-photos-service.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MEDIA: service %u issued at slot %u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MEDIA: service %u received by %s' > /dev/null

# 0390 checks application paths, media services and the low supply guard.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0390-rodin-apps-and-power.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0390-rodin-apps-and-power.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN APPS: bundled frameworks for %s' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN APPS: plugin container result %d' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN POWER: low supply %u at %u mV' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN POWER: shutdown requested' > /dev/null

# 0391 keeps the screenshot service separate and supports Settings media queries.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0391-rodin-screenshots-and-settings.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0391-rodin-screenshots-and-settings.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'com.apple.tcc.kTCCServicePhotosAdd' > /dev/null
grep -F 'strcmp(id, "com.apple.Preferences")' dxb/xnu/bsd/kern/sweet_amfi.c > /dev/null

# 0392 measures the supply and isolates display-blocking faults.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0392-rodin-supply-and-gpu-recovery.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0392-rodin-supply-and-gpu-recovery.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN POWER: reset controller poll' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: stopping faulted app group' > /dev/null


# 0393 records the boot cause and wakes the CPU governor on activity.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0393-rodin-idle-and-boot-cause.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0393-rodin-idle-and-boot-cause.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN POWER: LK boot up' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'quiet display' > /dev/null
# 0394 limits the GPU and CPU by degrees of battery heat.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0394-rodin-battery-heat-by-degrees.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0394-rodin-battery-heat-by-degrees.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'battery above 46 C' > /dev/null
# 0395 reports per-CPU busy time and the processes and kernel threads that use the CPU.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0395-rodin-top.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0395-rodin-top.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOP PROC ms:' > /dev/null
# 0396 does not start vmd and aggregated (rodinnoexec=) and skips idle threads in RODIN TOP.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0396-rodin-noexec.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0396-rodin-noexec.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'refused (rodinnoexec)' > /dev/null
# 0397 gives the refused exec an exit reason (xnu157 panicked without one).
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0397-rodin-noexec-reason.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0397-rodin-noexec-reason.patch"
# 0398 fixes kernel races (PMIF, GPIO, conn_pages, Wi-Fi), RODIN TOP UB/saturation, UFS log ring, real battery temp.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0398-rodin-kernel-races-and-bugs.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0398-rodin-kernel-races-and-bugs.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: conn_pages table full (%u) at 0x%08x' > /dev/null
# 0399 virtualizes Mali VMs/CSGs (64 VMs/32 groups on 7 AS/8 CSGs), fixes GPU UAF/locks, hardens fault recovery.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0399-rodin-mali-vm-multiplex-and-fault-fix.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0399-rodin-mali-vm-multiplex-and-fault-fix.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: unmapped faulted AS%u for group %u to complete terminate' > /dev/null
# 0400 adds per-cluster CPU DVFS, GPU/Wi-Fi/display-off idle power savings, and faster boot.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0400-rodin-power-dvfs-and-idle.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0400-rodin-power-dvfs-and-idle.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CPUFREQ: per-cluster DVFS %s (ceiling %u %%)' > /dev/null
# 0401 unmaps faulted AS before CSG_TERMINATE, adds full Mali GPU/MCU reset recovery, and fixes Wi-Fi init order/pool.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0401-rodin-mali-fault-reset-and-wifi-init.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0401-rodin-mali-fault-reset-and-wifi-init.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MALI GPU: GPU/MCU recovery #%u complete' > /dev/null
# 0402 raises RT6160 buck-boost to 3.65 V for Wi-Fi VCN33, fixes Mali MMU_IRQ false fault logs, and suppresses noexec crash reports.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0402-rodin-wifi-buckboost-mali-fixes.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0402-rodin-wifi-buckboost-mali-fixes.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: rt6160@75 reg4=' > /dev/null
# 0403 restores 0395 Wi-Fi/DRAM bring-up timing and tunes touch-only CPU boost and Mali PWROFF timer.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0403-rodin-wifi-timing-and-power.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0403-rodin-wifi-timing-and-power.patch"
grep -F 'rodin_touch_activity' dxb/xnu/bsd/dev/rodin_input.c > /dev/null
# 0404 fixes Wi-Fi cold-boot RF cal + MT6363/MT6368 PMIC OP_EN, raises touch SPI1 to 12 MHz, boosts cluster 0 during swaps, adds battery info & memfloor.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0404-rodin-wifi-coldboot-touch-fb-memfloor.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0404-rodin-wifi-coldboot-touch-fb-memfloor.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN WIFI: cal EMI +0xb701a0 after:' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN MEMFLOOR:' > /dev/null
# 0405 raises MT6375 ICHG to 1500 mA (<42 C guard) and logs read-only MT6363 TOP/RST/STRUP registers to locate SELFWDT.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0405-rodin-charger-ichg-and-selfwdt-probe.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0405-rodin-charger-ichg-and-selfwdt-probe.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CHARGER: MT6375 ICHG %u -> %u mA' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN PMIC: MT6363 poll %u 0a08:' > /dev/null
# 0406 disarms MT6363 SELFWDT (0x0a14 bit 0, 80 s PWRKEY hang timer) via STRUP protect key if needed.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0406-rodin-disarm-pmic-selfwdt.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0406-rodin-disarm-pmic-selfwdt.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN PMIC: MT6363 SELFWDT 0x0a14:' > /dev/null
# 0407 enables @rpath for all apps, 3rd-party Photos TCC token redemption, FileProvider APFS/HFS compat, AKS Keychain wrap, and DisplayPipe alignment dicts.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0407-rodin-apps-rpath-keychain-fsapfs-fbalign.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0407-rodin-apps-rpath-keychain-fsapfs-fbalign.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AKS: compat key sel=%u' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN HFSAPFS: HFS vnop_ioctl wrapped' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN FSAPFS: %s exec' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: DisplayPipe alignment dictionaries published' > /dev/null
# 0408 adds presentFill dirty-row skipping, multi-format Mali surfaceImport, 6 ms THP poll, and smoother CPU DVFS.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0408-rodin-opt-fb-dirty-mali-surf-touch-dvfs.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0408-rodin-opt-fb-dirty-mali-surf-touch-dvfs.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'sweetfb_dirty' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'dirty-skip %llu/%llu rows' > /dev/null
# 0409 adds MT6899 stereo audio driver (/dev/hakios-audio, FS19XX+AW88261) + pre-launchd HAL installer, Nagram SweetSurface fixes, wallpaper memfloor, and kernel FPS tuning.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0409-rodin-audio-wallpapers-fps.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0409-rodin-audio-wallpapers-fps.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AUDIO: /dev/hakios-audio ready' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AUDIO: HakiosAudio.driver sync' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'IOSurfaceClientAddress' > /dev/null
# 0410 parks stock Apple HAL at HAL.rodin-original (with rodinaudio=0 rollback) and fixes MT6899 I2C6 v2 + ETDM0 SmartPA probe.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0410-rodin-audio-hal-park-and-i2c6.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0410-rodin-audio-hal-park-and-i2c6.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AUDIO: parked Apple HAL -> HAL.rodin-original' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AUDIO: I2C6 cg=0x%x TIMING=0x%04x' > /dev/null
# 0411 fixes S24_LE sample shift (sl<<8), full ETDM0_CON1/SMC_INIT setup, FS1958 cold-init from fs19xx.fsm, dither stop race, and -12 dB headroom.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0411-rodin-audio-s24le-etdm-fs1958.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0411-rodin-audio-s24le-etdm-fs1958.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN AUDIO: FS19XX 0x%02x cold-init r14=0x%04x' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'rodin_audio_headroom' > /dev/null
# 0412 fixes core-7 render-thread binding and DVFSRC 6378/3094/1542 scaling, adds 3000 mA MT6375 AICR+ICHG fast charge, SiH6887 haptics, Nagram surface wrap fallbacks, and idle/thermal reductions.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0412-rodin-fps-dvfsrc-chg3a-vib-photos.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0412-rodin-fps-dvfsrc-chg3a-vib-photos.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN VIB: I2C0' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'rodin_chg_ma' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'bound to core %u (cpu %d) after %u submits' > /dev/null
# 0413 adds MT6899 camera (/dev/hakios-cam), LSM6DSVQ IMU + 0x20/0x8A auto-rotate, OLED DCS 0x28/0x10 sleep + 4095 HBM, GT9916K DT2W, 24-bit FS1958 audio, UFS PAN fix, 1+3+4 scheduler, 8GB VM, HFS SSD, and Mali/FB/TCP optimizations.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0413-rodin-cam-imu-oled-dt2w-24bit-pan-fps-opt.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0413-rodin-cam-imu-oled-dt2w-24bit-pan-fps-opt.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN THP: double-tap wake' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'SWEET FB: OLED panel entered deep sleep' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'hakios-cam' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'rodin_orient_force' > /dev/null
# 0414 keeps io_map MMIO pages permanently mapped in rodin_imu.c (16 KB pmap_remove_options panic fix) and avoids 0x8f560000 Wi-Fi DMA pool.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0414-rodin-imu-keep-iomap.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0414-rodin-imu-keep-iomap.patch"
# 0415 fixes MT6363 VUFS18 1.8V camera DOVDD + OP_EN2 enable under rodin_pmif_mtx, I2C7/IMP_S physical bases (0x11d02000/0x11d03000), mtk_i2c_init_hw softreset, WRRD start bit, and 36-bit CAMSV1 DMA allocation.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0415-rodin-cam-i2c-vufs18-dma36.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0415-rodin-cam-i2c-vufs18-dma36.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CAM: MT6363 VUFS18 vosel=' > /dev/null
# 0416 brings back 0412's touch SPI loop at 12 MHz with IC info retries, removes ElleKit's safe mode mark at boot, and keeps the row bytes a surface's creator gave.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0416-rodin-touch-spi-safemode-surface-rows.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0416-rodin-touch-spi-safemode-surface-rows.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN TOUCH: IC info try %d at %u MHz' > /dev/null
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN: ElleKit safe mode mark' > /dev/null
# 0417 powers the camera's receiver through the right controller (0x1163e000), releases its bus protection and gives its clocks a parent.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0417-rodin-cam-power.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0417-rodin-cam-power.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CAM: receiver %s: camsv' > /dev/null
# 0418 counts a camera frame only when it is in memory, tries three places for it, and logs where it got stuck.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0418-rodin-cam-frames-in-memory.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0418-rodin-cam-frames-in-memory.patch"
strings dxb/fakeroot/System/Library/Kernels/kernel.development.sweet | grep -F 'RODIN CAM: next place: %s' > /dev/null
# 0419 takes the camera's 30 MiB mapping from the kernel map: the 8 MiB I/O map is too small and panics.
git -C dxb/xnu apply "$GITHUB_WORKSPACE/xnu/patches/0419-rodin-cam-map.patch"
git -C dxb/xnu apply --reverse --check "$GITHUB_WORKSPACE/xnu/patches/0419-rodin-cam-map.patch"
