# Metal on lake: what it needs, and where to start (13 December)

Metal is the layer this port does not have yet, and it is the answer to the question "why do most
applications show a black screen or hang". CoreAnimation draws with Mesa's panfrost through OpenGL
ES (`gl=1`, 26-54 fps on 12 December), and the applications that hang are the ones whose first
scene asks for a Metal device: `MobileTimer` (Clock), `Preferences`, `MobileSMS` are killed by
runningboardd after 5 s with `0x8badf00d` -- "failed to terminate gracefully", a hang, not a crash.
Settings and a few others draw, because they go through the GL/compositor path.

## What the A32 port learned (docs/metal-a32.md of hakios-a32)

Metal on a Mali needs four things, and the hard one is public:

1. **The kernel's service says what plug-in to use.** `IOAcceleratorES::setProperties` sets
   `MetalPluginName` and `MetalPluginClassName` on the framebuffer service, gated on boot-arg
   `metal=1`; Metal reads them, opens `/System/Library/Extensions/<name>.bundle` and takes the
   class from it. The A32 calls this "the only thing that kept Metal from finding the driver".
2. **The Mali Metal runtime** -- `userland/src/redwoodmetal.m` of the public `y2sios` port
   (402 KB; `RedwoodMetalDevice`, command queue/buffer/encoders, textures, pipelines), built as
   `libredwoodmetal.dylib` + `RedwoodMetal.bundle`.
3. **The AIR compiler** -- `libredwoodair.dylib` (9.3 MB), from Mesa built with
   `tools/mk-mesa.sh AIR=1 DRIVERS=softpipe,panfrost`: AIR bitcode to NIR to panfrost's Bifrost
   compiler, so `.metallib` from the system can be compiled for Mali.
4. **A bind of that bundle into `/System/Library/Extensions`** (a union bind: Apple's
   `AGXMetalA11` and `AppleMetalGLRenderer` must stay visible), and it must happen in the
   `emmc_root=1` path too -- the A32 first built it only in `flash_root()` and Metal found nothing.

Boot-args: `mali=1 gl=1 metal=1`.

## What lake already has

* `kernel/iokit/Kernel/MiniIOMobileFramebuffer.cpp` (in the overlay patch): `setProperties` with
  `MetalPluginName`/`MetalPluginClassName`, gated on `metal=1`. Present.
* `kernel/iokit/Kernel/RedwoodMali.cpp` and `bsd/dev/redwood_mali.c`: the A32's panfrost client
  (DRM syncobjs, `submit_ex` with `out_sync`, `SetLabelBO`) and its driver additions
  (`redwood_mali_done/last/to_memory`, four `GET_PARAM`s), ported on 11 December. The kernel side
  is therefore done as far as the A32's document describes it.
* User land: `GL=1` image builds in `hakios-xnu-kernel/userland` (with our Mesa from
  `hakios-mtk/xnu-deps/build/mesa/out` copied in, `built-from` set to that tree's patch hash),
  and `libhakios.gl.dylib` + `libhakios.sb.dylib` work. `hakios-metal/` in that tree is the
  **Adreno** driver (PM4/A6xx) and is not usable for Mali.
* Boot-args in use: `cpus=6 (only 3 of 6 came up), touchscreen=3 mali=1 mtk_cpufreq=3 scp_step=7
  mali_mhz=800 bind_cpu=1 gl=1 fbscale=2 fbfit=3 fb_threads=4 fb_filter=0 fb_beat=0
  touch_poll_us=2000 fb_flip=1 fb_flip_base=0x7d508000 fb_flip_size=0x1050000 metal=1
  metal_plugin=1`. `metal=1` does nothing yet: there is no plug-in in the image.

## The steps, in order

1. **Mesa with AIR** (local, ~15 min):
   ```sh
   cd ~/hakios-mtk
   export PATH=/tmp/opencode/hosttools/usr/bin:$PATH \
          PYTHONPATH=/tmp/opencode/hosttools/usr/lib/python3/dist-packages \
          BISON_PKGDATADIR=/tmp/opencode/hosttools/usr/share/bison M4=/tmp/opencode/hosttools/usr/bin/m4
   AIR=1 DRIVERS="softpipe,panfrost" ./tools/mk-mesa.sh
   ls xnu-deps/build/mesa/out/air_run        # the AIR frontend ran
   ```
   (meson/ninja/bison/flex/m4 may have to be fetched into `/tmp/opencode/hosttools` again with
   `apt-get download`; the venv at `xnu-deps/build/mesa/venv` must exist with
   `--system-site-packages --without-pip`.)

2. **The Mali Metal runtime**: fetch `userland/src/redwoodmetal.m` from
   `github.com/stormtroopxyz/y2sios` (branch `main`), put it in
   `hakios-xnu-kernel/userland/src/`, and give `userland/build.sh` its `METAL=1` path the way the
   A32's tree does it (`lib/libredwoodair.dylib`, `lib/libredwoodmetal.dylib`,
   `lib/RedwoodMetal.bundle`, `bin/metal_props`, `bin/metal_drv_test`). Compare with
   `hakios-a32/userland/build.sh`'s `METAL` block and with `docs/metal-a32.md` "What was built".

3. **The bind** in `userland/src/init.c`: `/Extensions/RedwoodMetal.bundle` at
   `/redwood/lib/RedwoodMetal.bundle`, union-bound over `/System/Library/Extensions`, in the
   `emmc_root=1` path as well (the A32's mistake was to do it only in `flash_root()`).

4. **A probe run**, `metal=1`: `bin/metal_props` should set `MetalPluginName = RedwoodMetal` and
   `MetalPluginClassName = RedwoodMetalDevice`, `bin/metal_drv_test` should sweep the classes and
   print `MTLCreateSystemDefaultDevice() = RedwoodMetalDevice`. Their log is the template:

   ```
   IOAcceleratorES: MetalPluginName = RedwoodMetal, set by metal_props
   metal_props: Metal would open /System/Library/Extensions/RedwoodMetal.bundle: it is there
   drvtest: sweep: MTLCreateSystemDefaultDevice() = RedwoodMetalDevice
   RedwoodMali: request 0xbf, 8 bytes      (SYNCOBJ_CREATE)
   m2m-nodev: I DEV the compiler library Mali-G52 r1 (Panfrost)
   ```

5. **Then the applications**: with a Metal device present, Clock and the rest should stop
   hanging; if they still do, the next suspect is the app's own scene setup and not the driver.

## Traps already paid for

* The A32's `say_run` exists because a job's output ends at `/dev/console` and is lost: it runs a
  program with its output on a pipe and sends every line to `kern.<port>.say` (our kernel's is
  `kern.redwood.say`).
* `metal=1` alone does nothing without the bundle and the bind; `metal_plugin=1` is not a boot-arg
  the kernel reads.
* `cpus=6` on 13 December gave `GenericARMPE: 3 of 6 processors are running`; keep `cpus=4` until
  the core bring-up is understood, and do not combine it with a Metal test (one change at a time).
* The loader's window is 256 KB (`CHAIN_OFFSET 0x40000`): a static buffer bigger than ~190 KB in
  `mtkloader` overruns the Android Image at `0x400c0000` and the phone bootloops (13 December).
  The log's middle now goes to pmsg instead (160 KB, after `host_keep`).
* Apple's framework work in `redwoodmetal.m` needs the `.metallib` path
  (`/System/Library/CoreImage/...`) for the first dispatch test; the A32's first kernel was
  `MetalFaceMask_InitMinMax`.

## 13 December: what was built, and where it stopped

Done, in the tree at `/home/semion/hakios-xnu-kernel`:

* `tools/mesa/air-panfrost.patch` replaced with the y2sios one (the old one declared `air_run`
  only); `tools/mk-mesa.sh` now builds `libredwoodair.dylib` too when `AIR=1`
  (`A=1` build: 7,639,496 bytes, 42 `rwa_*` functions). It lives in
  `xnu-deps/build/mesa/out/` and is copied into `userland` by the build.
* `userland/src/`: `redwoodmetal.m` (402 KB), `redwooddrawable.m`, `redwood_drawable.h`, `m2m.h`,
  `metal_props.c`, `metal_drv_test.m`, `metal_plugin.plist`, `say_run.c` (from the A32's
  `tools/say_run.c`, writing to `kern.redwood.say` with `kern.hakios.say` as the fallback).
* `userland/build.sh`: a `MALI_METAL=1` block compiles `libredwoodmetal.dylib`, the
  `RedwoodMetal` bundle, `metal_props`, `metal_drv_test`, `say_run`; the small image gets
  `libredwoodmetal.dylib`, `libredwoodair.dylib`, `bin/metal_props`, `bin/metal_drv_test`,
  `lib/RedwoodMetal.bundle/{RedwoodMetal,Info.plist}`; the system image gets
  `System/Library/Extensions/RedwoodMetal.bundle -> /redwood/lib/RedwoodMetal.bundle` through a
  manifest line (`120777 0 0 <path> <target>`), which mkapfs makes from the manifest alone.
* `userland/rc.jobs.metal`: the probe -- `metal_props show`, `on`, `metal_drv_test`, `off`.
* The image was built with `MALI_METAL=1 GL=1 RC_JOBS=rc.jobs.metal` (system 3.48 GB, root 4 MB)
  and flashed (`xnusys` + `boot_a`), and the kernel says
  `IOAcceleratorES: metal=1: this service takes MetalPluginName and MetalPluginClassName from
  user space`. In the image: `/redwood/bin/metal_props`, `/redwood/lib/RedwoodMetal.bundle/{
  RedwoodMetal,Info.plist}`, `/redwood/lib/libredwoodmetal.dylib`, `/redwood/lib/libredwoodair.dylib`.

**It stopped here**: the probe printed nothing, and by the older runs' logs it never has -- the
`com.hakios.demo` job (the one that runs `rc.jobs`) has produced no output in any run, `cpu_test`
included. So before Metal can be measured, two things must be told apart:

1. does the job run at all? Put `/bin/echo HAKIOS-JOB-RAN > /dev/console` as the first line of
   `rc.jobs` and look at the screen (console writes are not in the kernel log), or replace it with
   a tool that writes to `kern.redwood.say` directly;
2. if it runs, does `say_run` reach the kernel log? `sysctl kern.redwood.say` from the job is the
   check.

Only then does `metal_props on` mean anything, and the next things to look for are the A32's lines:
`IOAcceleratorES: MetalPluginName = RedwoodMetal, set by metal_props`,
`Metal would open /System/Library/Extensions/RedwoodMetal.bundle: it is there`,
`drvtest: sweep: MTLCreateSystemDefaultDevice() = RedwoodMetalDevice`,
`m2m-nodev: I DEV the compiler library Mali-G52 r1 (Panfrost)`.

## 13 December, later: the symlink is in the image, the job still does not run

`tools/apfs/apfs.py stat system.apfs /System/Library/LaunchDaemons` on the built image:

```
mode 120777 (rwxrwxrwx)  size 22  symlink -> /redwood/LaunchDaemons
```

so the link the port means is really there (it comes from a manifest line, because the staging
tree's link was being replaced by Apple's 491-entry directory), and `/redwood/LaunchDaemons` holds
both Apple's plists (`com.apple.notifyd.plist` shows in init's listing) and
`com.hakios.demo.plist`. SpringBoard, backboardd and the rest of Apple's jobs do start, so launchd
reads that directory. Yet nothing in a run mentions `com.hakios.demo`, and neither marker of
`rc.jobs` (`HAKIOS-JOB-RAN-ON-SCREEN` on the console, `HAKIOS-JOB-RAN-IN-LOG` through
`sysctl kern.redwood.say`) appears in the log.

The next things to try, in order:

1. **Ask launchd about it.** From `init`, before it execs anything else, a line
   `/bin/launchctl print system/com.hakios.demo > /dev/console` (or `launchctl list | grep hakios`)
   says whether the job is known at all: unknown = the plist is skipped, known-but-idle = it is
   refused at start.
2. **Start it from `init` instead of launchd**: `init` already takes a file of commands; run
   `/redwood/bin/metal_props on` and `/redwood/bin/metal_drv_test` from `src/init.c` directly (a
   `fork`/`exec` of the probe after `mount_writable`), which takes launchd out of the picture for
   the measurement.
3. **Or from the SpringBoard injection** (`libhakios.sb.dylib`, which is in the image and does
   load): a Darwin notification of ours (`com.redwood.metal`) that runs the probe, the same road
   `rwtouch notify` already uses.
4. The plist itself is worth one look: `ProcessType Interactive` with `AbandonProcessGroup` is
   what the older trees used and what works on the A32; if `launchctl print` shows it, this is not
   the plist.

## 13 December, last try: from init, and why that is silent too

`init` (process 1) runs `/redwood/etc/rc` before it becomes launchd, and that file is the natural
place to put the probe ("the accelerator service is the kernel's, so Metal can be asked before any
daemon exists" -- the A32 measured it that way first). Two lines were added there:

```
/redwood/bin/say_run /redwood/bin/metal_props show
/redwood/bin/say_run /redwood/bin/metal_props on
/redwood/bin/say_run /redwood/bin/metal_drv_test
```

Nothing came out. The reason is the one thing `init` cannot give them: **the dyld shared cache is
not in place yet at that point** (init is static -- `libmini/mini.c` -- and the system's dyld cache
is what every dynamic program of the image needs). A dynamically linked `say_run` started before
launchd cannot even begin, and its loader's complaint goes to the console, not to the kernel log.

So all three roads tried on 13 December are silent for their own reason:

* `com.hakios.demo` from launchd: the plist is in the image and in a directory launchd reads, and
  launchd never names it in the log. The binaries are **unsigned** (`ldid` is not installed on this
  machine, so `build.sh`'s signing steps are skipped), and that is the next thing to rule out.
* the same from `init`: no dyld cache yet (above).
* the kernel log itself (`sysctl kern.redwood.say` from a *static* helper) would answer both
  questions at once: a static tool that writes one line to `kern.redwood.say` proves that the job
  and the log road work, without dyld. **That is the smallest next step**, and it can be built from
  `libmini` the way `init` is.

Then, in order: install `ldid` and sign what the job runs; if the job still does not start, take
road 3 -- the SpringBoard injection, which is known to load (it is how `libhakios.sb.dylib` gets
into SpringBoard) and which can run the probe on a Darwin notification of ours.

## 13 December, night: Metal is found

The road that worked is the third one -- the SpringBoard injection. `libhakios.sb.dylib` is loaded
into SpringBoard on every boot (it is how the status bar's visual provider is replaced), and a
constructor in it, gated on boot-arg `metal=1`, waits twenty seconds and then runs the probe
through `say_run` in a thread of its own. `init` was the missing piece in all the earlier
attempts: the image had been built with the *compiled* `init`, the one that fails "create the
directories of the data volume", and with it no injection happens at all (no `hakios-gl` lines, no
GPU client). `prebuilt/userland/init` is the one that works, and with it back in the image:

```
metal_props: set MetalPluginName=RedwoodMetal, MetalPluginClassName=RedwoodMetalDevice
metal_props: Metal would open /System/Library/Extensions/RedwoodMetal.bundle: it is there
m2m-nodev: I DEV the compiler library Mali-G52 r1 (Panfrost)
drvtest: before anything, MTLCreateSystemDefaultDevice() = RedwoodMetalDevice
drvtest: sweep: of 420 methods RedwoodMetalDevice requires, 0 are unanswered and 0 are answered
         by an abstract stub of Apple's
```

So all four pieces of the A32's document are now in place on lake: the kernel's `setProperties`
under `metal=1`, the y2sios runtime, the AIR compiler (`libredwoodair`, "the compiler library
Mali-G52 r1 (Panfrost)") and the bundle under `/System/Library/Extensions`.

## What is measured next

The same constructor asks SpringBoard to open Clock (`com.apple.mobiletimer` through
`LSApplicationWorkspace`) and fifteen seconds later looks for its process in `KERN_PROC`:

```
metalprobe: com.apple.mobiletimer asked for through LSApplicationWorkspace
metalprobe: MobileTimer is alive, pid N (15 s after the launch)      -- or "did not start"
```

That answers the 12 December question -- black screens because the applications hung waiting for a
Metal device -- without anyone having to touch the phone.
