# Known issues

Read this before reporting. Please don't open a new issue for what is listed here; if you have
something new about one, add it with your logs to the issue named.

## First boot stuck (v0.1)

On v0.1, a boot that stays on the Apple logo or "Starting iOS for the first time" has three known
causes, all fixed in [v0.2](https://github.com/tiann/iDroid/releases/tag/v0.2):

- on Adreno GPUs, backboardd aborted with `Metal failed to build render pipeline` (`luma_boost_lph`,
  which needs `VK_EXT_attachment_feedback_loop_layout`): #2;
- the first boot of a new system waited for a daemon v0.1 had removed: #43;
- iconservicesagent crashed, so the Home Screen had no icons: #6.

**Uninstall v0.1 first**, then install the latest release and let it download and prepare the
firmware again: a system v0.1 prepared does not get the fixes.

## Fixed in v0.5

Seen on v0.4 and fixed in [v0.5](https://github.com/tiann/iDroid/releases/tag/v0.5), which installs
over it and keeps the iOS system; these need no new issue:

- **Safari's page stays black or white, or freezes after its first frame**, while Safari's own bar
  still answers: `com.apple.WebKit.GPU` aborted on a `TwoPlaneBlend` pipeline the GPU host refused
  (#113, #294). #152 draws those blends in the shader.
- **The boot stays on the Apple logo**, every Control widget trapping: #342, fixed by #356.
- **The screen freezes a second after the Home Screen shows** on the Adreno 740, with the phone
  getting hot: #367, fixed by #396.
- **No sound from music, videos or ringtones**: #491.
- **An IPA whose `Info.plist` is an XML property list is refused** as having no bundle identifier:
  #208, fixed by #336.
- **Flutter apps open to a black screen**: #341.

The rest of what v0.5 fixed and brought (haptics, the motion sensors, Home from Android's Back) is
in [its notes](https://github.com/tiann/iDroid/releases/tag/v0.5).

Still open in v0.5 and on `main`:

- **iOS shows Wi-Fi off and no cellular service.** iOS reaches the Internet through Android's
  connection whatever these show (#96): try a page in Safari. iOS has no cellular modem; showing
  Android's Wi-Fi in iOS is #235.
- **No network in some apps, or in all of iOS**: #210. The guest side's DNS bridge daemon
  (`idroid-dns`, built from `guest/dns/` by `scripts/build-dns.sh`) is the missing piece: the
  script needs Xcode (`xcrun -sdk iphoneos clang -arch arm64e`, then `codesign -s -`), so a build
  made on Windows ships no `assets/daemons/idroid-dns` for `fwprep job` to register, and apps
  that resolve through Network.framework never get an answer. ikernel's own resolver
  (`resolve4` in `kernel/bsd_net.cpp`) is intact. Building the bridge on a Mac and repackaging
  the app restores it. This fork bundles the daemon and the other three guest binaries from the
  official release APK, so its Windows builds ship them (below).
- **Photos draws a photo black at full size** (its thumbnail draws): #193.
- **Android's navigation gestures get in the way of iOS's** swipe up from the bottom and its
  swipes down from the top: #87. For the Home Screen, v0.5 takes a Back gesture from the right
  edge of the screen, or the Back button. A swipe an iOS app takes from the right edge itself
  (Safari's forward) does not reach it for that.

## This fork's Windows builds

Upstream's CI builds the guest daemons on macOS and fails the release if any is missing, so its
APKs carry them. A Windows build cannot (the guest daemons need the iOS SDK and `codesign`), so
`scripts/build-apk.sh` finds nothing in `build/guest-*` and ships an APK with an empty
`assets/daemons/`. That caused two problems here, both fixed:

- **The first screen sat on "Starting iOS…" for two minutes.** `home-ready` is written by
  `idroid-installd` (`guest/installer/`) when SpringBoard finishes starting; with the daemon absent
  it is never written, so the panel waited out its 120-second ready window before showing the
  desktop even though the host boots in about a second. This build stages the four guest binaries —
  `idroid-installd`, `idroid-dns`, `iDroidAudio.driver`, `ISP.mediacapture` — taken from the
  official v0.6 release APK (the same ad-hoc-signed arm64e binaries CI ships) into the paths
  `build-apk.sh` packages, so the APK carries them and `GuestFiles` installs them into the root at
  every boot. `PanelView.setBootReadyWindow` also shortens the ready window to 30 s on a boot that
  is not the first.
- **No sound and no camera.** The same staging restores `assets/audio/iDroidAudio.driver` and
  `assets/camera/ISP.mediacapture`, which the Windows build had been missing.

The binaries are iDroid's own GPL guest code, extracted for local use only; `build/` is git-
ignored, so they are never committed.

Seen in v246 logs and still open, separate from the boot time:

- **Guest crash storm after the Home Screen shows.** The log fills with a PosterBoard restart loop
  (`guest breakpoint (brk) signal 5`), WidgetKit control widgets trapping with `Can't create
  CHSIntentReference … nilError` (WorldClock, Calculator, LauncherControl, BarcodeScanner,
  HomeEnergy, Podcasts), and SpringBoard plus widgets killed by `host signal 9` — an external kill
  from the Android side (low-memory killer or HyperOS), not from the guest. The desktop still comes
  up; these are guest- and host-side and tracked separately.

## How long it takes

On the test phone (Adreno 840), preparing the firmware takes about two minutes after the download,
and the first boot reaches the Home Screen in about 40 seconds; later boots take under a minute. A
first boot still short of the Home Screen after several minutes is stuck, not loading: report it
with the logs.

## What a device needs

The first-run guide checks these; a device with a red item cannot run iDroid for now, and needs
no issue.

| Requirement | Notes |
| --- | --- |
| LSE atomics | Older cores such as Cortex-A73/A53 (the Snapdragon 685's) lack them and **will not be supported**: iOS has about a million of these instructions, and doing them in software would make it too slow (#17). |
| Linux 5.13 or later, or a 5.10 kernel with the PAC key-control prctl backported (e.g. Android 5.10 GKI); 5.10 where the processor has no PAuth | Only a system update from the maker can bring a newer kernel; an app cannot (#33). |
| 8 GB of memory | |
| 50 GB of free storage | |

Processors without `paca`/`pacg` (such as the Dimensity 9500): #68 removed that requirement in
[v0.3](https://github.com/tiann/iDroid/releases/tag/v0.3) (#20).

## GPU

| GPU | State |
| --- | --- |
| Adreno | Mostly supported: the test phone has an Adreno 840, and the first-boot problem on the 750, 825, 829 and 830 is fixed in v0.2. The Adreno 740 (Snapdragon 8 Gen 2), whose Qualcomm driver is below the floor, draws through Mesa's Turnip, which the package carries ([docs/gpu/adreno-740-turnip.md](docs/gpu/adreno-740-turnip.md)). Some models fail the GPU check (the Snapdragon 7 Gen 4's, #61). |
| Mali | Supported where the driver clears the runtime's floor (tested on Mali-G715 / Pixel 9a and Pixel 9 Pro XL, and Mali-G2 Ultra NX / Dimensity 9600 Pro, Vulkan 1.4). Mali GPUs without `VK_EXT_robustness2::nullDescriptor` (e.g. Mali-G720, Mali-G925) can try the Mali compat layer the package carries when it is built with it (`gpu-host --mali`, [docs/gpu/mali-dimensity.md](docs/gpu/mali-dimensity.md)), which stands in for that extension; those that also lack `logicOp`/`dualSrcBlend` still draw on the CPU and remain tracked in #28 (#103). On the Mali-G925 the compat layer clears the floor and the small floor is the default (v0.0.10), so the window server composites on the CPU while apps draw with the GPU. The full floor was tried (v0.0.9) and does render the liquid glass, but on this GPU backboardd's pipeline builds then stall for about 60 s at a time (command 0x107, one frame per minute), which freezes the UI and takes the editor down while typing; the full floor is therefore not the default. The earlier claim here that the full floor "kills the guest outright" was a misattribution - the app was closed by the user, not killed by the floor; the real full-floor cost is the stall, not a kill. True dual-source blending or a pre-warmed pipeline cache in the translator would remove the stall and let the full floor (and the glass) become the default again; Settings' "CPU drawing" stays the stable fallback. |
| PowerVR | Not yet, as above. Tracked in #16. |

That is the case when the guide's "Graphics" item says the GPU cannot draw for iOS. To ask for a
GPU, give its tracking issue a 👍 or write in
[Discussions](https://github.com/tiann/iDroid/discussions/categories/ideas), rather than opening
an issue.

## The signing key

The project's signing key stays private: any APK signed with it installs as an update over the
official app. Sign your own builds with your own key and package name
([TRADEMARKS.md](TRADEMARKS.md)); the official app's logs need no rebuild (#57).

## How to report

Long-press iDroid's icon → **Settings** → **Share logs**, after the problem and before opening the
app again (each boot overwrites the log), and attach the ZIP file to a
[bug report](https://github.com/tiann/iDroid/issues/new/choose). A report without logs is closed
after a week.
