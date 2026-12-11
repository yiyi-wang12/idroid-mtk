# The Mali compat layer for Dimensity GPUs below the floor

Some Dimensity phones have a Mali GPU that metal2vulkan's runtime refuses even though the GPU
draws everything else well: the driver is below the floor because it lacks
`VK_EXT_robustness2::nullDescriptor`. The package can carry a compat layer
(`gpu/mtk/mali_compat.c`, started with `gpu-host --mali`) that stands in for that one extension,
so the floor passes with no change in the runtime itself. The devices are tracked in
[KNOWN-ISSUES.md](../../KNOWN-ISSUES.md) (#28, #103).

## The driver is below the floor

The runtime checks a floor of features as it starts (`floor.rs`), and two of them matter here:
`VkPhysicalDeviceRobustness2FeaturesEXT::nullDescriptor`, from `VK_EXT_robustness2`, and
`VkPhysicalDeviceFeatures::dualSrcBlend`. Mali drivers before r44 (the vendor stacks shipped with
the Mali-G720 and the Mali-G925, for example) do not implement `VK_EXT_robustness2` at all, so
the runtime refuses the device and iOS draws on the CPU, although the GPU takes everything else
the floor asks for.

The runtime is not changed to lower the floor: the layer exists so that the device answers what
the floor asks for, and then makes those answers true at use.

## How the layer is loaded

The same trick as `--driver`'s loader ([adreno-740-turnip.md](adreno-740-turnip.md)): the layer's
soname is `libvulkan.so.1`, the first name the runtime opens the loader by, and its on-disk name
is `libidroid_mali.so`, beside the host in the package's library directory. The system's own
loader has the soname `libvulkan.so`, without the `.1`, so the layer's `dlopen("libvulkan.so")`
gets the real one and never itself. `gpu-host --mali` dlopens the layer from the directory of its
own executable (`gpu/host/gpu-host.cpp`) and, when that succeeds, preloads it (`LD_PRELOAD`) so
the compile helpers' processes, which open a device too, get it as well. A layer that fails to
load is a warning in `gpu-host.log` and the host carries on without it; `--mali` together with
`--driver` is a usage error.

The app decides on its own (`app/src/.../Gpu.java`): on an MTK device (its `getprop` names a
MediaTek SoC, or an `mt*` or Dimensity board platform) it tries `mali` after the driver the last
host took a device with, before the device's own driver and Turnip, and only when the package
carries `lib/arm64-v8a/libidroid_mali.so`. `IDROID_MALI_COMPAT=0` in the environment turns the
layer off where it would run, `=1` forces it on; `IDROID_MALI_DEBUG=1` makes it verbose. Its log
lines begin `libidroid_mali:`.

## What it spoofs, and what it emulates

At `vkCreateDevice` the layer reads what the driver really has. Where the driver reports
`nullDescriptor` already (Mali-G715 on r54p3 and later, which this repository has tested for the
floor), it stays fully passive for that device. Where the driver does not, it advertises
`VK_EXT_robustness2` with `nullDescriptor=TRUE` so the floor passes, and then makes the answer
true:

- null descriptor writes (`VK_NULL_HANDLE` buffers, image views, samplers and texel buffer views,
  through `vkUpdateDescriptorSets`, push descriptor sets and descriptor update templates) are
  rewritten to small zero-filled stand-in objects, created once per device;
- blend states that use second-source factors (`SRC1`, `SRC1_COLOR`, ...) are rewritten to the
  first source's factor, which is what MaliBridge does on drivers without `dualSrcBlend`;
- a `pNext` robustness2 struct naming an extension the driver lacks is dropped, and the features
  the runtime asks for are clamped to what the driver has, so a device that also lacks
  `dualSrcBlend` is answered honestly and the floor fails as before.

Everything else is answered as the driver answers it: `robustImageAccess2`,
`robustBufferAccess2`, `logicOp` and every other feature and extension. The layer exports six
functions and nothing else (`gpu/mtk/mali_compat.map`).

## What it does not fix

A device that also lacks `dualSrcBlend`, or any other floor feature, still falls back to the CPU:
the layer clamps what it advertises to what the driver has, and the runtime's floor is the
runtime's. It does not intercept `vkCmdPushDescriptorSet2KHR` or
`vkCmdPushDescriptorSetWithTemplate2KHR` (the runtime does not use them), and it tracks at most
four `VkDevice`s per process.

## Built, packed, checked

`scripts/build-gpu.sh mtk` builds the layer and its probe into `build/gpu/mtk`;
`scripts/build-apk.sh` packs `libidroid_mali.so` into the package's `lib/arm64-v8a` when it is
there, and says so when it is not. `probe-mali` (from `gpu/mtk/probe-device.c`) checks a device
against the floor with and without the layer, and exits 0 where the floor passes, 1 where it does
not, 2 where the probe could not run:

```sh
scripts/build-gpu.sh mtk
adb push build/gpu/mtk/probe-mali build/gpu/mtk/libidroid_mali.so /data/local/tmp/
adb shell /data/local/tmp/probe-mali libvulkan.so          # the driver's honest answers
adb shell LD_PRELOAD=/data/local/tmp/libidroid_mali.so \
    /data/local/tmp/probe-mali                             # what the runtime would see
```

Verified on the build host: it compiles and links clean (`-Wall -Wextra -Werror`, NDK r27, API
33), exports exactly the six functions of its version script under the soname `libvulkan.so.1`,
and strips in place. It has not yet run on a device below the floor: the phones this repository
tested on (Mali-G715, Mali-G2 Ultra NX) take the passive path, and a report from a G720 or G925
phone is wanted (#28, #103).

## Design references

Clean room, no code copied: MaliBridge by ASEbrahim (GPL-3.0-or-later), for the nullDescriptor
emulation and the dual-source factor rewrite on Mali drivers; DroidDeck by David Cimo, for Vulkan
loader interposition patterns; LeeGao's Vulkan shim work (MIT), for the LD_PRELOAD/dlopen loader
indirection. Interface names, struct layouts and the soname trick are allowed per the repository's
policy.