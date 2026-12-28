# panvk-exynos

PanVK (Mesa) Vulkan driver builds for the Samsung Galaxy S20 Ultra, Exynos 990
(Mali-G77, Valhall v9, `mali_kbase` job-manager kernel interface), running LineageOS.

This repository holds only patches and build scripts. The driver sources are
[Mesa](https://gitlab.freedesktop.org/mesa/mesa) with the patch series from
[panvk-kbase-android](https://github.com/zenithblue-oss/panvk-kbase-android).
Both are pinned in `.github/workflows/build.yml`.

## Patches

| Patch | What it does |
| --- | --- |
| `0001-exynos990-android-wsi` | Linear swapchain buffers when the vendor gralloc mapper is unreachable; presentation without DRM syncobjs on v9. |
| `0002-kbase-jm-kernel-fence` | Exports a kernel fence at present instead of waiting for the GPU on the CPU. |
| `0003-jm-one-frame-ahead` | Lets the CPU run at most one frame ahead of the GPU. |

## Builds

The `build-driver` workflow produces three adrenotools-style zips:

- **test6**: patch 0001 only.
- **test7**: patches 0001 and 0002.
- **test8**: all three patches.

Unofficial and experimental.

## dr11: use the phone's own Mali driver

`dr11/` adds `VK_KHR_dynamic_rendering` to the stock Vulkan 1.1 driver by turning
it into render passes, so the game can run without PanVK. `install.sh` (root)
points the game's Vulkan proxy at it; `uninstall.sh` puts the original back.
The `build-dr11` workflow tests it on a software driver and builds it for Android.
