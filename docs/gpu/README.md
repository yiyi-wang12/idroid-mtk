# GPU Documentation

Engineering notes, root-cause investigations, and driver workaround references for iDroid's
hardware rendering stack (`reims-vgpu`, `metal2vulkan`, `gpu-host`, and Android Vulkan
drivers). For build instructions, architecture overview, and test commands, see
[gpu/README.md](../../gpu/README.md).

## Documents

- [In-place attachment reads (`[[color(n)]]`) on Adreno](in-place-attachment-reads.md) —
  root-cause analysis of the App Library / Today View speckle on Adreno 840 (four stacked
  causes, including the Qualcomm FlexRender single-subpass bug), the four-part fix in
  `gpu/patches/metal2vulkan`, ruled-out alternatives (such as
  `VK_KHR_dynamic_rendering_local_read`), compatibility invariants, and performance notes.
- [The Adreno 740 through Mesa's Turnip](adreno-740-turnip.md) — why Qualcomm's driver for the
  Snapdragon 8 Gen 2 is below metal2vulkan's floor, how `gpu-host --driver` loads Turnip through
  libadrenotools, the optional calibrated timestamps, and the `TP_UBWC_FLAG_HINT` mismatch behind
  diamond-shaped black dots.
- [The Mali compat layer for Dimensity GPUs below the floor](mali-dimensity.md) — why Mali
  drivers before r44 (the Mali-G720's and Mali-G925's) are below metal2vulkan's floor, how
  `gpu-host --mali` stands in for `VK_EXT_robustness2::nullDescriptor` and rewrites second-source
  blends, what it keeps honest, and the `probe-mali` check.
