# hull

Copyright (C) 2026 Nabeel Sowan <nabeel@vibes.se>

Some software can only be tested as part of a whole system: a daemon
that configures network interfaces and routes, an installer, an init
script, a program that loads kernel modules, a protocol that has to
survive a lossy link between five hosts. Testing it means having those
systems -- one machine, or a network of them, in a known state and
rebuilt for every run -- and each usual way of getting them covers only
part of the job. Containers start in milliseconds but share the host's
kernel; virtual machines have a kernel of their own but are set up in a
different tool; emulators reach other processors in a third; and wiring
several of them into a network to test against is a project of its
own, usually needing root. Older software has the same need from the
other side: it runs only on the system it was written for.

Hull runs machines from one short description. A machine is an ordinary
directory of files and a spec, and the same spec runs as a container on
the host's kernel, as a virtual machine with a kernel of its own, or
under full emulation, which can stand in for another processor or an
older system -- chosen by changing one line. Whichever it runs on, a
machine keeps the same address and the same way in, and where one way
cannot honour something the spec asks for, hull says so before anything
starts rather than letting the machine behave differently. Machines can
be joined into networks hull switches itself, whose links can be made
to lose, delay, reorder or damage traffic on purpose, and watched frame
by frame. None of it needs root or a daemon kept running, and published
container images can be used as they are, though a directory is enough.

# Emulators, virtual machines and containers are *not* for security

Hull is not a security tool. Containers, virtual machines and emulators
are often offered as a safe place to run a program you do not trust,
and the promise mostly does not hold. A machine has to share things
with its host to be useful -- a directory, a network, a device, and
always the processor and memory underneath -- and every one of those is
a way through. The software that draws the line has faults of its own,
and ways out of containers, virtual machines and emulators alike are
found every year. In practice, containers, virtual machines and
emulators often make matters worse: one host carrying many
machines is a single point of failure for all of them, and machines on
one host are joined to each other by more I/O -- virtual networks,
shared storage, the container runtime, hypervisor or emulator itself --
than programs on separate hardware, or even programs side by side on
one computer, each running as its own ordinary user rather than as
root.

The difference is in the interfaces. An operating system's interfaces,
and the line between one user and another, were designed for security
from the start. Virtual hardware was not: it began as a copy of devices
that only ever had to trust the driver talking to them, and over time
it is pulled between that legacy, the speed people want from it, and
whatever security can be fitted in around the two.

Part of the claim is true: a machine given no host files and no network
leaves a program less to reach, and a virtual machine's kernel keeps
some of its own faults from the host's. But that part comes with upkeep
that is easy to underestimate: a second system to keep patched, kernel
included, the program running it to keep patched as well, and settings
that undo the arrangement if one of them is wrong. The simpler measures
usually do more for less:

- not running what you do not trust;
- running a service as its own user that can read only what it needs;
- keeping software up to date;
- putting what truly matters on a computer of its own.

Use hull to test and to simulate, and if you use it to keep something
out, know which of these properties you are relying on and what it
costs to keep it true.

# How hull differs from its neighbours

Hull is not one more container runtime. Docker and Podman run containers;
Incus runs containers and virtual machines from images, through a
daemon running as root; Vagrant and libvirt set up virtual machines;
containerlab and Mininet build test networks, as root. Hull brings
their testing uses together in one file, and today adds what none of
them has:

- **One file, three ways to run it.** `--backend vm` or `--backend emu`
  moves a machine from namespaces on the host's kernel to a KVM guest or
  to TCG emulation; `--backend docker` hands it to a Docker daemon where
  one is wanted. A project copied with `rsync` runs unchanged on chroot,
  vm, emu and docker, with the same output and its port at the same
  address, which `make check-flip` holds it to -- the first three with
  Docker absent.
- **A directory is a machine.** Point the spec at a directory and run;
  no image is built or stored. Images are there when wanted: `hull pull`
  and `hull push` speak to any OCI registry, `hull build` caches each
  step by its parent, its instructions and its inputs, and the store is
  plain files and readable manifests, which `hull diff` compares entry
  by entry.
- **No root, and no daemon.** Each user gets a small core that starts
  when needed and leaves when idle; the chroot and qemu engines run as
  the user. Packages install inside a machine with their owners kept,
  by the user's subordinate id range, and a stored image keeps them.
  `hull doctor` names any one-time setting a host is missing and the
  line that gives it.
- **Differences reported, not discovered.** `hull plan` lists every
  field of a spec as native, emulated at a stated cost, or rejected with
  the reason, for the backend chosen, before anything runs; `hull check`
  does it for several backends at once.
- **Networks to test against.** Machines on chroot and on vms join one
  layer-2 segment, switched by hull, as the user. Given a subnet, they
  are addressed, named to each other and answered by hull's own DNS;
  given an IPv6 one beside it or in its place, by either family or both,
  and advertised for SLAAC where asked, when solicited or every interval;
  and given a way out through
  hull at the segment's `.1` and `::1` where a machine has no network of
  its own.
  Each link can lose, delay, reorder, duplicate, corrupt or rate-limit
  traffic in netem's terms, changed while running; frames can be
  dropped, rewritten or replayed by pattern, or injected; and any link
  can be captured to a pcap file, with counts of what happened to every
  frame -- in the spec, or at runtime by `hull segment NAME`.
- **WiFi between machines.** `(wifi (air "house") (radios 2))` gives a vm
  radios that hear every other machine on that air, so an access point
  on one and a station on another join as they would in a room; `hull
  air house signal sta ap1=-40 ap2=-75` sets what each hears, so a test
  can make a station roam, or walk it out of range. Or give places and
  walk it: `hull air house place ap1 0 0`, `place ap2 60 0`, `place sta 5
  0`, then `hull air house move sta 55 0 15` walks the station to the
  second access point in 15 seconds, what each hears worked out from the
  distance as it goes -- for tuning a handover against a real walk.
  `hull air house model shadow=6 fading=3 seed=1` adds what walls and a
  moving room do to it, a fixed loss on each link and a flicker each
  fifth of a second, the same again for the same seed; `move` takes
  several legs, `X Y SECONDS` each. `hull air house record walk.rec`
  writes each station's signal from each access point as it changes,
  with the time and where the station stood, so a test can say where it
  roamed -- and each step's UTC time, each link's path loss, shadow,
  walls and fading, and the test's own `hull air house mark TEXT`, to
  line up with a guest's log. `hull air house wall 57.5 1 57.5 10 20`
  puts a 20 dB wall there, lost by every link whose path crosses it, so
  a station walking behind it hears less there; `hull air house where
  sta` says where it stands and what each link is made of now. Places
  and walks go in the spec too, `(place (x 5) (y 0) (walk (to (x 55) (y
  0) (seconds 15))))`, the walk beginning as the machine runs, so a test
  times nothing by hand.
  An emulated phone joins one too, `(wifi (air "house") (radios 1))`: its
  own Wi-Fi settings list the access points the vms run, as strong as its
  place makes them, so an app can be tried as the signal goes and returns,
  its screen off or on. An access point that is the phone's way to the
  internet is to keep each connection's window small: `project.md`, *A way
  out behind an access point*, has the line.
  LoRa and nRF24L01+ boards on an air are placed the same way, and an ESP32's,
  C3's, C6's or S3's WiFi joins one, `(tuning (pc (wifi (air "house"))))`: its
  firmware's station among the vms' radios, joining the access points
  they run, open, WPA2, WPA3 (SAE, hash-to-element, management frames
  protected), transition or OWE (WPA3 and OWE measured on the ESP32 and
  the C3, WPA2 on all four): its MAC's CCMP is modelled with the keys
  its driver installs, so hostapd, a capture and Wireshark see real 802.11
  encryption, and a deauthentication forged without the keys is ignored.
  Each frame takes air time by its rate, and a channel carries one at a
  time, taking turns among the stations waiting, so the stations of one
  access point share what it carries equally and one on another channel
  does not; `hull air
  house channels` shows how busy each channel was.
- **Bluetooth LE between machines.** `(bluetooth (air "house"))` gives a
  vm an LE controller, `hci0`, on that air: BlueZ's own tools in the
  guest advertise (`btmgmt add-adv`), scan (`btmgmt find`) and connect
  (`l2test`, GATT), each hearing the others by `hull air house place
  NAME X Y tx=0` -- 5 m apart a scan reports -61 dBm, past about 46 m
  nothing -- and a link drops by its supervision timeout when one walks
  out of range. The same line on an ESP32, C3 or S3 board puts the
  controller its firmware drives on that air, so a phone's or a gateway's
  side can be tested against the firmware as built: pairing, GATT, and
  walking away. And on an emulated Android phone it puts the phone's own
  Bluetooth there, so an app and the board it is for find each other,
  pair and talk with neither on a desk.
- **What a board's pins put out.** `hull exec ID -- pin 5` says an ESP32's,
  C3's, C6's or S3's level there, or its PWM's rate and duty, and `hull exec
  ID -- pulses 4` each infrared frame or string of WS2812 colours its RMT
  sent, level by level in nanoseconds with its carrier, as it says of the
  colours an STM32L475 sends by its SPI, `pulses PB15`. And `hull exec ID2 --
  pulses 5 send "$(hull exec ID -- pulses 4)"` points the one's remote
  control at the other, as an infrared receiver there would hear it. An
  ESP32's, an STM32F100's and an STM32L475's converters to a voltage are
  read by `dac`.
- **What comes in on them.** On an ESP, an Arduino, a Blue Pill or an
  STM32L475, `hull exec ID -- pin 9 0` presses a button (an Arduino's pins by
  the numbers on the board, an STM32's as `PA0`), `adc A0 1100mV` sets an
  analog input, and `pulses 8 clock 1000 25` puts 1 kHz there, a quarter of
  it high, until `clock off`: a fan's tachometer or a flow meter for the
  firmware to measure. `i2c 0x42 w04 r2` is a master on the I2C bus, where
  the board is the device at 0x42.
- **What a knob, a platter and a coil are at.** `(i2c (device (type as5600)))`,
  `ldc1614` and, on an STM32L475, `(spi (device (type as5047p) (bus spi1)
  (select PA2)))` put a control's sensors on the board, and `hull exec ID --
  spi as5047p speed 33.3` turns the platter.
- **What a board draws.** An ST7789 or ILI9341 colour display on an ESP32's,
  C3's, C6's or S3's SPI, `(spi (device (type st7789) (bus spi2) (clock 7)
  (data 6) (select 14) (dc 15) (reset 21) (light 22) (width 240) (height
  240)))`, or the one a
  `waveshare-esp32c6-lcd-1-3` comes with: `hull screenshot ID now.png` writes
  what is seen on it, dark without its backlight, and hull-gui's Board Parts
  shows it as it changes. An e-paper on an SSD1680 is `(type ssd1680)` with
  its `(busy PIN)`, refreshed whole or in part as slowly as one is, ghosts
  included.
- **A board's SD card.** `(spi (device (type sd_card) (bus spi1) (select
  PA4) (image "./card.img")))` puts one on the SPI of an Arduino, an
  STM32F1, a B-L475E-IOT01A or an ESP32, C3, C6 or S3, holding that image or
  `(size "4G")` of zeros. Firmware that gets a CRC or an address wrong is
  refused as a card refuses it; `(bad 7)` is a block that fails, `(power_cut
  12)` cuts the power half way through the twelfth one written, and `hull
  exec ID -- spi sd_card out` pulls the card. `(bus sdmmc)` is an ESP32's or
  S3's own pins for one, an ESP32-CAM's, where it has no faults.
- **Thermometers on a wire.** `(onewire (device (type ds18b20) (pin 4)))`
  puts a DS18B20 on a pin of an ESP32's, C3's, C6's, S3's, ESP8266's,
  STM32L475's or Arduino's, several on one line if wanted; `hull exec ID --
  onewire ds18b20 temperature -10.5` warms or cools it, and `off` unplugs it.
- **What a board plays and hears.** `(tuning (pc (speaker "./played.wav")
  (microphone "./heard.wav")))` keeps what an ESP32's, C3's, C6's or S3's
  I2S sends a converter, and gives its microphone a file, or `tone`; `hull
  exec ID -- sound` says the rate, the framing, the pins and what ran dry.
  `hull exec ID -- touch 4 on` puts a finger on an ESP32's or S3's pad.
- **802.15.4 and 6LoWPAN between machines.** `(wpan (air "house")
  (channel 15))` gives a vm `wpan0`, the radio under Thread and Zigbee,
  on that air: `ip link add link wpan0 name lowpan0 type lowpan` in the
  guest and IPv6 crosses to the others on its channel, heard by where
  they are placed -- 10 m apart at `tx=0` pings answer, past about
  100 m nothing. `make check-wpan` tests it.
- **GPS that follows the walk.** `(gnss (air "house"))` gives a vm a
  serial port, ttyS0 unless `(port N)` says otherwise, on which a GNSS
  receiver says NMEA once a second -- `$GPRMC`, `$GPGGA`, `$GPGSA`,
  `$GPGSV` -- for gpsd or a plain `cat`: where the machine is placed on
  the air as latitude and longitude, from `hull air house origin
  59.3293 18.0686`, its speed and course while it walks, the host's UTC,
  and no fix until it is placed. `hull line gnss-ID` shows the same on
  the host. `make check-gnss` tests it.
- **A modem.** `(modem mbim)` gives a vm a USB MBIM modem of hull's
  own, which Linux's cdc_mbim binds: a test SIM, registration at home,
  a bearer and its addresses by MBIM, its data out through the NAT,
  and one APN refused by its cause for the failure case. `(modem at)`
  is the other kind of module: AT commands on `/dev/ttyACM0` and an
  Ethernet link, `usb0`, whose carrier follows the context and whose
  address comes by DHCP. On either, the APN `drop` is a bearer the
  network takes down three seconds after it comes up, told as a module
  tells it, for testing what notices a lost connection.
- **DOS on the network.** A DOS machine on a segment speaks IPX on it,
  as Ethernet frames a DOS PC with Novell's drivers would send.
- **Serial lines, as segments are for Ethernet.** `(lines "modem")`
  puts a machine's serial port on a line of hull's: two machines on one
  are a null-modem cable -- vms, PCs and DOS machines alike -- and
  anything else joins by the line's socket: `hull line NAME` at a
  terminal or in a pipe, a pty through socat for a terminal program,
  or a real serial port of the host the same way.
- **CAN buses for boards.** `(can "body")` puts the CAN controller of an
  ESP32, C3, C6, S3, STM32F103 or STM32L475, or an MCP2515 on an Arduino, on a bus
  of hull's, where a frame wants somebody to acknowledge it, a board at
  the wrong bit rate spoils the others' frames, and `hull exec ID -- can
  errors 3` or `can short on` is what happens to its wire. `hull can
  body` logs and sends frames as can-utils does, and `--join can0`
  brings in Linux's CAN, a real adapter too.
- **A kernel of its own when the test needs one.** A vm boots hull's
  own small kernel, with the modules network tests load --
  `mac80211_hwsim` radios, `pppoe`, nftables -- or the host's kernel
  with every module it has, or a kernel given as a file or carried by
  the image, and the image's own init can run as PID 1 on a vm, on
  chroot or on docker.
- **The host's devices.** USB by vendor and product or by port, serial
  and parallel ports, and PCI by VFIO, each held by one machine at a
  time.
- **Disks as files, and back onto drives.** A disc, floppy or disk image
  is imported as its files plus only the bytes no file explains --
  copy-protection sectors included -- and given back byte for byte. A
  `(disk …)` -- label, partitions, filesystems (ext, FAT, compressed
  btrfs), boot code, SYSLINUX or EXTLINUX -- is written to a USB stick or a disk at
  that drive's own size, as the user, and read back; an imported disk
  is described that way too, so its files go onto a drive of another
  size. A PC runs from such a collection with no image made, and what
  its guest writes comes back as files while it runs. `dd` copies an
  image as it is, and systemd-repart builds partitions but not from a
  description of an old disk or for a BIOS
  bootloader.
- **Built for scripts.** A machine's exit status and output are `hull
  run`'s, and a killed `hull run`, `SIGKILL` included, takes its machine
  with it, where a Docker container belongs to the daemon and outlives
  the job that started it.

# A first machine

A rootless runtime for machines to test against, built on plain files. One
`hull.conf` describes a machine, and changing one line moves it between a
namespace on the host's kernel, a KVM virtual machine, and full software
emulation. The machine runs from the same directory of files on each, at
the same address, reached the same way.

```scheme
(machine
  (hostname "web")
  (source "dir:./rootfs")
  (mutable overlay)
  (command "/usr/sbin/nginx" "-g" "daemon off;")
  (ports (port (host 8080) (guest 80))))
```

```sh
hull run                    # in namespaces of its own, on the host's kernel
hull run --backend vm       # the same machine, in a KVM guest
hull run --backend emu      # the same, under TCG, with no KVM at all
curl web.hull:8080          # the same address on each; the name once the NSS
                            # module is installed (below), else hull ps gives it
hull ssh web                # a shell in it, whichever it runs on
```

- **Files first.** A plain directory is the deployable unit. An image
  store, for snapshots, builds, registries and deduplication, is there
  when you want it and out of the way when you do not.
- **No root, and no root daemon.** Each user gets a small core that
  starts when needed and leaves when idle. Nothing is installed as root to
  run a machine.
- **No silent differences between backends.** Every field of a spec is
  checked against what the chosen backend declares it can do, and refused
  with a reason where it cannot be honoured, before anything runs.
- **Built for scripts.** CI servers, test rigs and a developer's shell
  drive it the same way: a machine's exit status is `hull run`'s, its
  output is `hull run`'s, and a killed `hull run` takes its machine with
  it.

# Backends

A backend is a **class**, which says how a machine is run -- on the
host's kernel, on a kernel of its own, or emulated -- implemented by one
or more **engines**. `(backend vm)` asks for a class and lets hull
choose the engine; `(backend chroot)` names one. With
neither, a machine is on the ns class, whose default engine is chroot,
hull's own and rootless; docker is used only when a file names it. `hull
engines` prints every engine's declared capabilities, and `hull plan`
shows what a given file would get on a given backend, field by field, as
`native`, `emulated` (honoured, at a stated cost) or `rejected` (with the
reason, and where one exists, the `--accept` token that takes it anyway).

| Engine | Class | Runs as | Kernel | Needs | Status |
|---|---|---|---|---|---|
| `chroot` | ns | namespaces | the host's | user namespaces; pasta for its own network | written |
| `qemu` | vm | hardware virtualization | its own | `/dev/kvm`, `/dev/vhost-vsock`, qemu, passt | written |
| `qemu` | emu | software emulation | its own | `/dev/vhost-vsock`, qemu, passt | written |
| `docker` | ns | namespaces | the host's | a Docker daemon | written, optional |
| `dosbox` | dos | full PC emulation | DOS | dosbox | written |
| `dosemu` | dos | DOS on the host's CPU | FreeDOS (fdpp) | dosemu2 | written |
| `nes` | console | a NES and its cartridge, Mesen2's core | none | the `hull-nes` package, or `make install-nes` | written |
| `genesis` | console | a Mega Drive (Genesis) and its cartridge, or a Mega CD and its disc, Genesis Plus GX's core; a 32X cartridge, PicoDrive's | none | the `hull-genesis` package, or `make install-genesis`; for a disc, your own BIOS dump | written |
| `apple2` | micro | an Apple II, II plus or IIe, AppleWin's core | none | the `hull-apple2` package, or `make install-apple2`, and your own ROM dumps | written |
| `qemu-pc` | pc | a whole PC, by KVM or emulated | the guest's own | qemu | written |
| `virtualbox` | vm | hardware virtualization, inside a qemu vm | its own | VirtualBox's `vboxdrv`, `/dev/kvm`, `hull virtualbox fetch` | written |
| `virtualbox-pc` | pc | a whole PC under VirtualBox, inside a qemu vm | the guest's own | as `virtualbox`; `(backend virtualbox)` with a PC's media | written |
| `android-emulator` | mobile | an Android phone, Google's emulator | Android's | your Android SDK's emulator and a system image, `/dev/kvm` | written |
| `cuttlefish` | mobile | an Android phone, AOSP's virtual device, its keys in a TPM | Android's | a Cuttlefish host package and its images, `/dev/kvm`, passt | written |
| `android-device` | mobile | a real Android phone, by USB or the network | its own | adb, and USB debugging allowed on the phone | written |
| vmware | vm | hardware virtualization | its own | the hypervisor | designed |
| hyperv | vm | hardware virtualization | its own | Windows | reserved |
| `board` | hw | anything hull reaches by ssh | its own | a pool of boards in `pools.conf`, each its sshd, `unshare` and `tar` | written |

## chroot — namespaces, as the user

The reference engine. A machine is a set of Linux namespaces of its own --
user, mount, pid, uts, and network unless it asks for the host's -- over
its directory, entered with `pivot_root`, run by an init of hull's that
reaps and passes signals, or under the image's own init. It is a process
tree on the host's kernel, so it costs almost nothing to start.

**When you want it:** running a build, a test suite or a tool from a
directory or an image, quickly and often; `hull build`'s steps, which run
on it; several machines on a network of their own, cheaply; any host
where nothing else is available, since it needs only user namespaces.

**Pros**
- Starts in milliseconds, with no guest to boot and no memory reserved.
- Needs little: user namespaces, on by default on Debian and Fedora, and
  pasta, passt's own package, for a network of the machine's own.
- A network of its own by default, `(network nat)`: `eth0` behind pasta's
  NAT, the host's resolver, and `ports` forwarded from the machine's
  stable address, as a vm's are. `(network host)` shares the host's
  instead, and `(network none)` gives `lo` alone.
- On `(segments …)` beside NAT or `(network none)`, a NIC on each, so
  chroot machines and vms share one wire, with addresses and names where
  the segment has a subnet, and with `(gateway true)` a way out through
  hull at its `.1` and `::1` for a machine of `(network none)`.
- Files in the machine are the files on disk: no protocol in between, so
  inotify, locks and mmap behave exactly as on the host.
- Writes in place, `(mutable direct)`, or into an overlay,
  `(mutable overlay)`, which leaves the directory untouched; its writes
  are held in memory, or kept in a directory of yours with
  `(upper PATH)`, and `(layers …)` stacks more directories beneath.
- Many uids where the host gives the user a subordinate range: a
  package's own system users work, apt needs nothing special, and a
  stored image's owners are given back in the machine.
- The image's own init as PID 1 with `(init PATH)`, hull's init going on
  as its child.
- Host devices with `(devices …)`, bound in by their nodes, at the host's
  own timing.
- The graphics card with `(graphics_card (memory "4G"))`: its nodes, and
  that much of its memory leased of dirigent before the command starts,
  which waits its turn where others have the card.
- `cpus` and `memory` as ceilings, by a systemd scope from the user's
  manager, or with no systemd in a cgroup of the user's own, which the
  package's boot service gives each user named in `/etc/hull/users`
  (one to a line, then `/etc/init.d/hull restart` as root). Where there
  is neither, such a machine is refused, and `hull doctor` names the fix.
- A user's machines yielding to the rest of the host, by a number after
  the name in `/etc/hull/users`: `ann 10` weighs all of hers together at
  10 against a login session's 100 where the processors are contended,
  and costs nothing where they are not. Root's to set. `(cpu_weight N)`
  then shares that out among her machines.
- Cores and memory the host's load cannot take, `(guaranteed (cpus 4)
  (memory "2G"))`, for a test that must not be starved -- and for
  measuring, `(benchmark ...)`, below, *Benchmarking*: CPUs no other process
  runs on while the machine does, and memory never reclaimed from it,
  within what `/etc/hull/users` gives the user (`ann cpus=4
  memory=8G`, at most 8 CPUs). The cores are root's to give: hull-root,
  installed setuid by `make install-root`, gives them where
  `/etc/hull/root.conf` says `ann * guaranteed.cpus`; the memory needs
  no root. A pool of them, `(pools (quiet (guaranteed true)))`, queues
  runs for the reserved cores. While one runs, the kernel's `io.cost`
  is on for the host's disks with the machine weighted above the rest,
  and off again after it. Measured on a loaded host: a guaranteed
  machine's 1 ms wakes stayed under 100 us late at the 99th percentile
  where an ordinary one's went to 4 ms, and beside a neighbour flooding
  the disk it kept 100 of its 390 reads a second where an ordinary one
  kept 7 to 14 of as many. On chroot, and on a vm, where qemu and its network are what is
  given them.
- Nested namespaces work inside it: `unshare -rn` and rootless tools run
  in a machine.
- A foreign architecture's tree, `(arch arm64)` (or arm, riscv64,
  ppc64le, s390x), its programs translated by the host's qemu-user,
  registered in the machine's own binfmt_misc: no root, nothing set up on
  the host, and the plan says it is emulated.

**Cons**
- The host's kernel, shared: a machine can load no module, set no global
  sysctl, and a kernel fault in it is the host's.
- The host kernel's faults are the machine's too: whatever a user
  namespace can reach, the machine can.

**Caveats**
- **Without a subordinate range, one uid is mapped**, the user's, as
  root, and the machine says so on its stderr with the way round: a
  chown to another of its users fails, and apt wants
  `-o APT::Sandbox::User=root`. `hull doctor` gives the line that adds a
  range.
- **Writes under `(mutable overlay)` are memory unless kept**: installing
  a gigabyte of packages in a run holds a gigabyte. Keep them with
  `(upper PATH)`, or put them in the image with `hull build`, whose steps
  are stored on disk.
- `cpus` and `memory` are refused, not run unlimited, where the user's
  systemd manager gives no scope and the core's cgroup is not the
  user's; `hull doctor` says how either is had.
- **A test run on the host's own programs, with nothing installed in a
  tree:** the host's `/`, read-only with all that is mounted beneath it,
  and empty places over what a run should neither see nor fill. The
  source goes in at a path of its own, `(processes N)` and `(memory
  "16G")` bound the rest where `hull doctor` says limits can be given,
  and the run ends by itself. An overlay cannot stand on `/`, whose
  mounts a user may not uncover. Where no volume is writable, `(user
  "1000:1000")` runs it as a user of your subordinate range and not as
  you, so that it can read and leave nothing of yours.

  ```scheme
  (machine (source "dir:/") (network none) (workdir "/home/src")
    (security (readonly_root true) (no_new_privs true))
    (scratch (size "8G") (paths "/home" "/tmp" "/var/tmp" "/dev/shm" "/run"))
    (volumes (volume (host "./src") (guest "/home/src")))
    (time_limit "30m")
    (command "make" "check"))
  ```
- `(network bridge)` needs root: a core run as root, or root mode, where
  the host's owner lists the plan and hull-root puts the machine's NIC
  on the bridge. `(segments …)` cannot go with `(network host)`, a NIC
  needing a namespace of the user's own.
- `(source "dir:/")` in place is the host's own system; with `(security
  (readonly_root true))` nothing of it can be written, what is mounted
  beneath included, and `(tmpfs "/home" "/tmp" "/run")` puts empty places
  over what a run should neither see nor write.

## qemu as vm — a KVM machine of its own

A virtual machine under KVM, with hull's agent as its init. By default
it boots hull's own small kernel as a microvm, in under half a second;
`(profile full)` makes it a q35 PC on the host's kernel, with all of the
host's modules, and a kernel can be given as a file or carried by the
image. The machine's directory and each volume are shares, by virtiofs
where virtiofsd is installed and by qemu's own 9p where it is not, the
agent mounts them, and everything hull asks of a machine -- exec, logs,
stats, a terminal, a forwarded port -- goes to the agent over vsock. By
default the network is passt, in user space, so no bridge, tap or root
is involved. On the host's kernel it boots in about two seconds.

**When you want it:** anything the host's kernel must not be shared for,
or cannot be: loading modules (`mac80211_hwsim` radios, `hci_vhci`,
`pppoe`), changing sysctls, building network topologies with netns and
bridges as the guest's real root, testing an init system, or running
software that needs a kernel other than the host's. Several machines on
a wire of their own, `(segments …)`, vms and chroot machines together,
for testing network software against real layer 2.

**Pros**
- A kernel of its own: root in the guest is real root of that kernel,
  with no namespace's limits, so `modprobe`, `sysctl`, `ip netns`, `tc`,
  `nftables` and raw sockets all work as on hardware.
- Its kernel's modules are the guest's, shared read-only at
  `/lib/modules/<release>`, so a workload's own `modprobe` finds them:
  hull's own set, for network tests, or every one of the host's.
- A guest kernel that crashes ends the guest, not the host, so a test may
  break the kernel on purpose.
- A kernel other than the host's: `(kernel "path:FILE")` boots one of
  your own, and `(kernel image)` the image's `/hull/kernel`, so a guest
  can run another kernel version, or one built without a feature.
- Its own network, by passt, as the user, with ports forwarded from the
  machine's stable address and UDP as well as TCP; `(network none)` for
  no NIC but its segments', and `(network bridge)` from a core run as
  root.
- `(segments "wire" …)`: a NIC per named segment, after passt's, on a
  learning switch in the user's core, shared with chroot machines on the
  same segment. Bare, the guest sets its own address; given a subnet,
  hull addresses each machine, names them to each other, and answers DNS
  at the segment's `.1`; with `(gateway true)` a guest of
  `(network none)` goes out through `.1` and `::1`.
- `(devices …)`: USB devices, serial and parallel ports, and PCI by VFIO,
  each held by one machine at a time. USB and the parallel port are
  passed by qemu, so their timing is not the host's, and the plan says
  so.
- `(init "/sbin/init")`: the image's own init, systemd or OpenRC, as PID
  1, with the agent going on beside it.
- `(media (medium (type nor) (source "image:./flash.img")))`: a NOR
  flash for testing embedded updates, the file the guest's `/dev/mtd0`.
  Its writes land in the file as the guest makes them, so killing the
  machine is a power cut -- `hull stop --power-cut ID` does it, where
  `hull stop` would sync first. JFFS2 survives it; UBI and UBIFS too
  on hull's own kernel (`make kernel`), whose phram is patched for UBI.
- `(type nand)` in its place is a NAND, with `(page "2K")`, `(block
  "128K")` and blocks that are `(bad 7)`, `(worn 5)`, or `(bitflips 9)`,
  whose reads the ECC mends until UBI moves their data and erases them;
  and on either,
  `(power_cut 1234)` cuts the power half way through the 1234th program
  or erase and says where. Run an update once with a large number to
  learn how many it takes, then once for each. Both want hull's own
  kernel.
- `(media (medium (type emmc) (source "image:./emmc.img")))`: an eMMC,
  with its boot partitions and RPMB, as `/dev/mmcblk0`; `make
  qemu-emmc` builds the qemu that has one, 10.2 or later.
- `(mutable overlay)` keeps every write in the guest's memory, so a
  machine can be broken freely and starts clean; `(upper PATH)` keeps
  them in a directory of yours instead, through the share.

**Cons**
- Memory is reserved: `(memory "1G")` is a gigabyte the host gives up
  while the machine runs, where on chroot it is a ceiling.
- A share between the machine and its files: slower than a bind mount,
  and 9p, with no virtiofsd installed, several times slower again across
  many small files. Changes made on the host are not seen by inotify in
  the guest, so `(fidelity inotify)` is refused unless accepted as
  polling, and under virtiofs can take a second to show at all;
  `(tuning (qemu (share 9p)))` pins 9p.
- x86_64, arm64, riscv64, s390x and ppc64le hosts, all but x86_64
  measured under emu rather than on their hardware.
- Needs `/dev/kvm` and `/dev/vhost-vsock` open to the user, and passt and
  the host arch's `qemu-system-*` installed; virtiofsd, its package of that name, is
  worth installing. `hull doctor` checks each.
  - The `kvm` group counts from your next login. A core started before
    it lacks the group: it gives way once no machine of it runs, and
    until then each command says so.
  - A host kernel you cannot read (Ubuntu's), or one built without 9p
    (Debian's cloud kernel), cannot be a guest's: `hull kernel fetch`
    downloads Debian's generic one, once, and vms boot that instead.

**Caveats**
- **The host's kernel unless one is given**: a distribution image boots
  on the kernel the host runs, unless the spec names another, until hull
  ships a small kernel of its own as the default.
- **The guest sees ids as a user namespace maps them**: qemu runs in
  one where you are root, so your files are root's in the guest and
  setuid-root programs work, and a file of any other owner or group is
  nobody's, 65534, as on chroot -- except in a stored image, whose owners
  are given back where your subordinate id range holds them. A chown to
  another id in a directory used in place is not kept on the host.
- **`(mutable direct)` writes through the share as the user**, so a chown
  in the guest does not hold, and an apt install with it; use
  `(mutable overlay)`, or
  put packages in the image.
- A volume may be one file, as docker's may; an editor that saves by
  renaming over it is refused, the file being a mount.
- With `(init …)`, the workload starts at once, not when the init says
  it is up; one that needs the init's services waits for them itself,
  `systemctl is-system-running --wait` say.
- A machine on a segment cannot outlive the core, `(on_disconnect keep)`,
  since the switch is the core's.
- `(network host)` is refused: a vm shares no network with the host.

## qemu as emu — the same machine, with no KVM

The vm class with hardware acceleration taken away: the same engine,
agent, shares and network, under qemu's TCG. A spec that runs on vm runs
here unchanged.

**When you want it:** a host with no `/dev/kvm`, as many CI runners and
nested environments are; a check that a machine behaves the same
without acceleration; and a tree of another architecture -- arm64,
32-bit arm, riscv64, ppc64le or s390x -- booted whole on an x86 laptop,
`(arch arm64)` being the one line that asks for it.

**Pros**
- No KVM needed: it runs wherever qemu does.
- Identical to vm in what it offers and how it is reached, so a file
  written for one runs on the other.

**Cons**
- Roughly 5 to 20 times slower than vm. A boot takes tens of seconds.
- Shares go by 9p: virtiofs writes behind the emulation's back, and
  programs started from one crashed. So a file's capabilities are lost
  on one, as hull says when it starts.
- `(tuning (emu (cores_scale 2)))` can over-provision vCPUs against TCG's
  cost, since one emulated core does less than a real one.

**Caveats**
- An x86_64 guest's CPU has no AVX or AVX2 unless its libc needs
  x86-64-v3 (RHEL 10 and the like): qemu's emulation of masked vector
  loads faults where a real CPU does not, and Qt's drawing uses them.
- A foreign architecture needs that architecture's qemu, kernel and
  agent: hull's own kernel for arm64 where `make kernel` built it,
  Debian's fetched one otherwise; the agent cross-built where the cross
  compiler is.
- Everything in vm's caveats applies.

## docker — an adapter for a daemon you already have

Drives a Docker daemon through its API, turning the spec into a
container. Present for the projects and hosts that already have Docker
and want hull's spec, address and SSH in front of it. **hull does not
need Docker**: the other three engines are hull's own.

**When you want it:** a host where Docker is the sanctioned runtime; an
image that must run in exactly docker's environment; or comparing a
machine on docker with the same machine on chroot or vm.

**Pros**
- Runs any image the daemon can, with docker's own exec, logs and
  networking under hull's names: `(network bridge)` is docker's own
  bridge, or the docker network `(bridge NAME)` names.
- `(devices …)` by docker's `--device`: USB, serial and parallel ports,
  plain nodes, and PCI by its VFIO group.
- A container is the daemon's, so it can be kept across a hull core's
  restart and taken back.

**Cons**
- **It inherits root**, from the daemon: whoever may drive dockerd is
  root by another name, which is the reason hull exists. Its declaration
  says `runs as root`. The workload itself runs as the user, so an image
  that needs root inside, an `apt-get` say, fails here; chroot maps root
  to the user instead. A capability, which docker grants only to root,
  is root mode's alone: the host's owner lists the user and the plan's
  hash in `/etc/hull/root.conf`, the run accepts that hash with
  `--accept root:sha256:…`, and every start, exec and stop is written to
  the host's audit log.
- A directory in place, `(mutable direct)`, is its entries bound into
  the container one by one, docker being unable to bind over `/`: a new
  file at the top of the tree, or in a directory docker mounts something
  in such as `/etc`, is refused there. An overlay is a `docker import`
  of the tree, kept by its hash.
- `(init …)` without root: hull's agent makes a user namespace in the
  user's own container and the image's init is PID 1 there, as on
  chroot, with docker's seccomp and AppArmor profiles left off for it.
  busybox init, OpenRC and sysvinit run; systemd does not, the
  container's cgroup being the daemon's root's. `(segments …)` work, a tap in the container made
  by hull-agent as its root, the container given `NET_ADMIN` and
  `/dev/net/tun` that its workload, the user, does not hold.

**Caveats**
- `/` in a container is root's, as docker makes every image's, while the
  files in it keep the user's ownership.
- An exposed secret shows in `docker inspect`, as all container
  environment does.

## virtualbox — VirtualBox's PC, as the user

VirtualBox on a host needs root for its module and will not run beside
KVM, so hull runs it inside a vm of its own. The same file flips onto it
by one line:

    hull virtualbox fetch        # once: the pinned package, into the cache
    hull run --backend virtualbox

| | |
|---|---|
| Root | the tree copied to a disk as it starts; writes go with the machine |
| Agent | over the guest's UART, relayed out of the outer vm: no port on the host |
| Ports | on the machine's address, as on qemu, at the UART's speed |
| Network | VirtualBox's NAT, or `(network none)` |
| Start | about a minute, nested; `hull exec` says *still booting* until then |
| Host needs | VirtualBox of the pinned version installed, for `vboxdrv.ko`, and `/dev/kvm` |
| SSH | `hull ssh`, the machine's host key, as on every engine |
| Volumes | VirtualBox's shared folders, by the kernel's own `vboxsf`: no Guest Additions in the image |
| Refused | `(mutable direct)`, layered and block volumes, `(on_disconnect keep)`, `hull pause` |

## qemu-pc — a whole PC, its system its own

The pc class boots what a PC's firmware can: an old Windows, OS/2, a
Linux of its day, from a disk, a CD-ROM or a floppy. No agent runs in
it, so `hull exec` is only its serial console: `source` says which drive boots,
and installing from a disc then booting the disk is one changed line.

```scheme
(machine
  (backend pc)
  (source "media:cdrom")          ; then "media:disk"
  (mutable direct)
  (memory "64M")
  (display window)
  (media
    (medium (type disk) (source "image:./c.img"))
    (medium (type cdrom) (source "dir:./setup-disc"))))
```

| | |
|---|---|
| Boots | `media:cdrom`, `media:disk`, `media:floppy`, or `image:./old.vmdk` attached as it came |
| Other hypervisors' machines | `hull run -f Old.vmx`, `-f Old.vbox`, or an exported `-f Box.ova` or `.ovf`, runs a VMware or VirtualBox machine from its own file: memory, processors, firmware, TPM, network card and every disk and disc where it attached them, what cannot be carried said; `hull plan --resolved -f` prints the spec to keep, and `hull import --machine Old.vbox ~/hull/old` copies it into a folder of hull's own, its disks converted to qcow2 |
| A Windows disk moved to another controller | `hull media boot-driver disk.vmdk ahci` (or `ide`) makes it start that controller's drivers at boot, so a VMware machine's LSI or NVMe Windows, given SATA here, does not stop with 0x7B. It writes into your disk, so only when asked; a volume Windows left hibernated or uncleanly unmounted wants `--discard-windows-state` too, and a registry with unwritten changes is refused -- shut Windows down fully where it last ran. Needs libguestfs-tools |
| And back | `hull export --bootable -f hull.conf box.ova` writes a machine as an appliance VirtualBox and VMware import: a pc machine's own disks, or a tree made bootable by BIOS (`make limine` once) |
| Media | an `image:` file (raw, qcow2, vmdk, vhd, vhdx, vdi), or a `dir:` collection of `hull media import`, its hash checked; a disk's served from its files, no image made |
| Writes | thrown away with the machine by default; `(mutable direct)` writes the image, or a collection's files: what the guest wrote is taken into them each time it pauses, only the MiB it touched read again |
| Growth | `(medium (type disk) (source "dir:./c") (size "8G"))` serves a collection larger, for the guest to grow its filesystem into |
| Disk sets | `hull media change ID floppy next.img` swaps a floppy or CD while it runs; no image takes it out |
| Snapshots | `hull snapshot take hull.conf before-update`, then `restore` or `delete` it, keeps a machine's disks as they were, every one together, inside its qcow2s, as VirtualBox's Snapshots do; given a running machine's id, its memory too; `hull stop --save ID` leaves a PC where it was, its next start carrying on there; a played NES, Apple II, Mega Drive or 32X the same, its whole state in files beside the game |
| Keyboard and screen | `hull type ID 'text'`, `hull key ID ctrl-alt-delete` and `hull screenshot ID now.png` drive an installer from a script; `(tuning (pc (boot_key 60)))` presses Enter for a disc's *Press any key* |
| Installs | `hull setup windows ISO DIR` (add `--virtualbox --drivers VIRTIO-WIN.iso` for VirtualBox, its Guest Additions installed for a Windows guest's 3D and virtio-win's network driver for its virtio card), `hull setup reactos ISO DIR` (both from New in hull-gui too), `hull setup freedos BOOT DIR` and `hull setup msdos FLOPPY DIR` make a directory that installs the system from your own disc or floppy with nobody at it, then boots its disk; `hull setup macos --osk FILE monterey DIR` fetches Apple's recovery image, checked against its signed chunklist, and OpenCore, for an install on the machine's screen; `--drivers` with your virtio-win disc gives Windows a desktop that follows hull-gui's window |
| Output | its first serial port is `hull run`'s output; powering off is exit 0 |
| Console | `hull exec -t ID -- console` joins your terminal to that port, nothing installed in the guest |
| SSH | `(ssh true)`: `ssh name.hull` reaches that console through the host's own OpenSSH, its host key as on any backend; a terminal only. A port forwarded to the guest's own sshd goes first, whole |
| Screen | `(display window)`, an SDL window on your X display, or `(display vnc)`, port 5900 at its address |
| Sound | `(tuning (pc (sound sb16)))`, or `adlib`, `gus`, `es1370`, `ac97`, `hda`; heard with a window. The PC speaker, an OPL's FM and the card are each a device of its own, and `(audio (log "sound.log") (record "sounds"))` logs each as it plays -- `0.404 speaker: a tone of 1000 Hz, -3 dBFS` -- and keeps each stream as a WAV, for a test nobody hears; a vm's virtio sound card, a NES's, a Mega Drive's or an Apple II's speaker the same |
| Network | none unless `(network nat)`; ports on the machine's own address |
| Tuning | `(tuning (pc (machine pc\|q35\|isapc) (firmware bios\|uefi\|hal9001) (vga …) (nic …) (accel …)))`; `hal9001` is hal9001's PC firmware (`emerge -n hal9001-pc-rom`), which boots a bootable export's disk without UEFI, and is `(tuning (vm (firmware hal9001)))` for a vm, booting hull's kernel faster under TCG |
| Other arches | `(arch arm64)`: an arm64 PC, qemu's virt machine under UEFI (Debian's `qemu-efi-aarch64`), emulated on an x86 host, by KVM on an arm64 one; its disks NVMe, its CDs and sticks USB, its screen a virtio GPU, its first serial port the console -- an arm64 Linux boots from its ISO as it came; the parts are the ones Windows on ARM drives with no added driver, which is not yet tried |
| Microcontrollers | `(tuning (pc (machine arduino-uno)))`, an STM32 such as `bluepill`, an 8051, a MIPS Malta, or an ESP32 such as `heltec-wifi-lora-32` (the `hull-esp-qemu` package, or `hull esp fetch` once) boots its firmware, the `image:`, its UART the console; an ESP32's, an LM3S6965's or an MPS2's Ethernet joins `(network nat)` or a segment; so does an Arduino's chip on its SPI, a W5500 by default or, `(nic enc28j60)` on an Uno, Microchip's ENC28J60 -- select on pin 10, INT on pin 2 -- with the errata of its rev. B7 silicon unless `(errata false)`, and `hull exec ID -- link down` pulls its cable; a Heltec's LoRa radio talks to others on `(lora NAME)`, in LoRa, FSK or OOK (an SX1262 in LoRa or GFSK, heard by the SX1276s), and `(cc1101 NAME)` puts a TI CC1101 on an ESP32's VSPI -- CS on GPIO 5, GDO0 on 2, GDO2 on 4, as the SmartRC CC1101 library wires one -- which talks FSK or OOK with them where set alike, by the distance between them where `hull air NAME place` puts the boards, two packets overlapping at a receiver lost there unless one is 6 dB the stronger (`hull segment lora-NAME` counts them `collided`), an ESP32's or ESP32-DevKitC's nRF24L01+, `(nrf24 NAME)`, wired as the RF24 library's examples have it -- VSPI, CSN on GPIO 5, CE on 4, IRQ on 16, so not on a board with a CC1101 or a LoRa radio -- sends by Enhanced ShockBurst on such an air, acknowledged by the board it addresses, with ack payloads, dynamic payloads and retransmission, MAX_RT where nothing hears it by the distance and the power its RF_SETUP sends at, the WiFi of an ESP32, C3, C6, S3 or ESP8266 joins an access point of your naming, `(wifi (ssid "home") (password "..."))`, WPA3's by SAE on an ESP32 or C3 with `(security wpa3)` or `transition`, or, `(wifi (air "house"))`, an access point hostapd runs in a vm on the same air, open, which it roams between as `hull air` moves it, and each of them and an ESP32-S3 sleeps and is woken, by `hull exec ID -- pin 33 0` as by a button; a LinkIt Smart 7688's pads likewise, `pin 38 0` its button pressed and `pin 44` what its LED's pad is at; a Linux on one is given `(initrd PATH)`, `(append TEXT)` and `(dtb PATH)` as U-Boot gives them; `(i2c (device (type sht31)) (device (type ssd1306)))` puts sensors, a clock, an EEPROM and a display on their bus, a device's `(bus "gpio21-22")` puts it on two pins the firmware works itself, as `SoftI2C` does, and `(bus "i2c1")` on an ESP32's or S3's second controller, or on an `stm32vldiscovery` its I2C1, the default, or `(bus "i2c2")`; `hull exec ID -- i2c sht31 temperature 21.5` is the weather and `i2c ssd1306` shows what is on the display, and hull-gui's Board Parts… both, with a box to set each measure; a Blue Pill's, a B-L475E-IOT01A's or an ESP32-S3's USB device is enumerated by a host you script, `(usb host)` and `hull exec ID -- usb setup 8006000100001200` then `usb in 0`, a line each with what the device answered; a B-L475E-IOT01A's pins by name, `hull exec ID -- pin PC13 0` its button pressed, `pin PE9 1` an encoder's edge that TIM1 to TIM5 count in encoder mode, `pin PC13` what it reads, `mco` the rate its PLL puts out on PA8 after MCOPRE's divider, `adc 1 2048` what ADC1's IN1 converts to, `pwr` its core voltage range and each time its clocks or flash wait states broke that range's limits, and `(hse 8000000)` a crystal on its HSE, which it comes without; its DWT cycle counter counts the core's clock, as SysTick does; an ESP32's `hull exec ID -- adc 0 2048` sets what ADC1's input 0 converts to, `adc 2.4 3000` ADC2's input 4, and `adc 2.0 1650mV` a voltage, converted by that input's attenuation; a C3's, C6's or S3's `adc offset 1 40,60,80,100` an error in steps at each attenuation, which its firmware's self-calibration finds; `hull exec ID -- power_cut 12` has the power go in the middle of the twelfth flash write from then, for an update that must survive it, and `hull cuts -f board.conf --boots old 'v1' --boots new 'v2'` cuts it in each write in turn and says what booted after each; `hull fleet -f board.conf --units 100 --for 600 --alive '^up'` runs a hundred of it, each its own chance, and counts those that no longer boot once their power is cycled; `(flash (worn 610) (flips 600x4) (runaway (pages 16)))` gives its flash worn sectors, bits lost while it was off and a chip that goes on writing by itself as its supply sags, and `(supply (dip_every "30s") (runaway_percent 5) (ram_percent 20))` dips that supply at random -- caught by the board's brown-out reset where its firmware turned that on, running the flash away where not; `hull exec ID -- supply dip` and `flash runaway 16` do either now, and `(seed N)` makes a run's chance again; `(nand (bad 3) (flips 7x400))` puts a W25N01GV SPI NAND on an ESP32's SPI2, as ESP-IDF's `spi_nand_flash` drives it, with factory bad blocks and an ECC that corrects a bit in each 528 bytes and says when it cannot; an ESP8266's, `d1-mini` or `nodemcu-v2`, boot ROM comes by `hull esp fetch` too (these by `make esp-qemu-lora install-esp-qemu`); `hull esp fetch micropython esp32` fetches MicroPython for one, to start from; in hull-gui, New makes one (Backend *board*, from its firmware or that MicroPython), Settings sets its board, WiFi, LoRa air and parts, the Network tab shows its air, Terminal (F7) is its console, which Ctrl-] leaves as it leaves `hull exec -t ID -- console`, and Machine > Power Cuts… and Fleet… run those two and show each run as it ends |

**When you want it:** a system that is not Linux and not DOS, or an old
VM's disk, run from a plain file with no VM manager around it.

FreeDOS and ReactOS boot from their publishers' images as they come. For
`ssh name.hull` to land at a DOS prompt, the system's own autoexec moves its
console to the port with `CTTY COM1`. FreeDOS 1.4 reads nothing there until
the BIOS keyboard has a key waiting, so run a program that stuffs one first;
`test/legacy_test.sh` writes the eight bytes.

## dosbox and dosemu — a DOS PC, for software written for one

The dos class has two engines, run as the user with no window, and the
same spec runs on either: `(backend dos)` takes DOSBox, `(backend
dosemu)` dosemu2. The machine's directory is drive `C:`, and the command
is a DOS command line, run from a batch of hull's.

| | dosbox | dosemu |
|---|---|---|
| How | emulates a whole PC, sound and VGA included | runs DOS code on the host's CPU, under FreeDOS |
| Suits | games, and software that wants the hardware | business software, tools, builds |
| Volumes | `/d` to `/z` as drives, `/h` hull's | `/g` to `/z`, `D:` to `F:` being dosemu2's |
| CD-ROM | a `dir:` collection, with audio tracks, or an ISO `image:` | a `dir:` collection, data only |
| Paths | no DOS syntax characters | no spaces either |
| Window | `(display window)`: DOSBox's own, its sound heard | none |
| Needs | `dosbox` (Debian packages it) | `dosemu`, built from source on Debian |

**When you want it:** a DOS program, a build tool or a test of one, run
from a directory and scripted like any other machine.

**Pros**
- No root, no device, no window.
- What a program writes through DOS is the machine's output, and its
  exit code is `hull run`'s status; a command DOS cannot find ends 127.
- A volume is a drive: `(guest "/g")` is `G:`. `env` entries are `SET`.
  A drive the emulator will not mount ends the run 125, naming it,
  before the command runs.
- A `(medium (type cdrom) …)` is a CD-ROM drive MSCDEX knows, at the
  first drive from `D:` nothing else holds, so an installer that looks
  for its disc finds it.
- Stopped, paused and measured as any machine.

**Cons**
- What a program draws on the screen is not its output, and a batch's
  own lines are not either: DOS redirects neither.
- No network, ports, segments, devices or SSH.

**Caveats**
- `<`, `>`, `|`, `%` and quotes are refused in the command and in `env`,
  being DOS syntax on a batch's line; a command line holds 126
  characters.
- The directory is written in place, or with `(mutable overlay)` a copy
  of it is, thrown away after: a copy, so a large tree costs its size.
- DOS lines end in CR LF, and the output keeps them.
- A disc with a `media.conf` is projected: its files made an ISO image,
  its audio tracks played from beside it, on DOSBox. Its copy-protection
  quirks are not replayed by either emulator, so such a disc is refused.

## nes — a NES cartridge, played or held to the hardware

`(backend nes)` runs a game from a directory: `(command "GAME.nes")`
names its ROM there. The engine runs `hull-nes`, hull's program around
the vendored Mesen2 core, as a child of its own; `hull-nes` alone speaks
s-expressions on stdin and stdout, for a program that drives the console
an instruction at a time and reads its whole state.

| | |
|---|---|
| Install | the `hull-nes` package from `make deb`, or `make install-nes`: `hull-nes` and `MesenCore.so`, apart from `hull` because the core is GPL-3 |
| Screen | `(display window)`, an SDL window, the keyboard pad 1 (arrows, X for A, Z for B, Enter, Right Shift); without one it runs unseen |
| Sound | heard with a window, and in hull-gui's view of it on a desktop; `hull exec ID -- sound` streams it |
| Saves | a battery cartridge's in `GAME.sav` beside the ROM, read at the start, written as it changes and at the end |
| Scripted | `(command "GAME.nes" --frames 600 --screenshot end.ppm)`: played that long, its last picture written in the directory |
| Mappers | NROM, MMC1, UxROM and CNROM are held by the tests; Mesen plays the rest |
| Held to | nestest, instruction by instruction, and blargg's CPU and PPU timing ROMs (`make check-nes`) |
| On a terminal | `(ssh true)`: `ssh NAME.hull` or `hull ssh NAME` plays it, drawn by hull-tui, Escape to leave; needs the host's sshd and hull-gui. hull-gui's Terminal (F7) does it here, in BeerSSH where that is installed, which draws pictures and plays sound |
| Watched | `hull exec ID -- view` streams its frames and takes pad 1; hull-gui plays it in its Screen tab, F8 opens it as a window (the way in hull-tui), and `hull-gui --play ID` |
| Chosen | hull-gui's Play a Game (Ctrl+G), or a ROM dropped on its window: a library of your game folders by the titles in the games' headers, zips read inside, searched; the machine made in `~/hull/NAME` with the game copied or unzipped beside it, and started |
| Refused | network, volumes, ports, any other `hull exec` |

## hull-snes — a Super NES, driven by requests

`hull-snes` is the Super NES beside `hull-nes`, around the same Mesen2
core: not an engine of hull's, a program for one that drives the console
an instruction at a time -- respec, which holds the rules it reads out of
cartridges to it.

| | |
|---|---|
| Install | the `hull-snes` package from `make deb`, which takes the core from `hull-nes`; or `make install-nes install-snes` |
| Requests | one s-expression a line on stdin and stdout: `(frames N)`, `(step N)`, `(until PC)`, `(input 0 b start)`, `(cpu)`, `(cpu set (a N))`, `(memory wram ADDR LEN)`, `(poke wram ADDR "HEX")`, `(save)`, `(load "HEX")`, `(log on)` and `(drain)`, `(marks)`, `(picture)`; the list is at the head of `snes/main.c` |
| Memories | `wram`, `sram`, `rom`, `vram`, `cgram`, `oam`, `aram` (the sound CPU's), and `bus`, the 65816's address space read without side effects |
| Write log | every write the 65816 and the DMA channels make, each with its instruction's 24-bit PC and the master clock |
| Marks | for each byte of the ROM, by its offset whatever the mapping: whether it ran, and which instruction last read it, by itself or by a DMA it started |
| Starts | the same every time: RAM zeroed (`--ram ff`, or `--ram random`) |
| Played | `hull-snes --window GAME.sfc`, the keyboard pad 1 (arrows, X A, Z B, S X, A Y, Q L, W R, Enter, Right Shift); save RAM in `GAME.srm` beside it |
| Held to | `make check-snes`: a cartridge of hull's own bytes, written by the test |

## apple2 — an Apple II, a home computer

`(backend apple2)` runs an Apple II from its disk images:
`(media (medium (type floppy) (source "image:./GAME.dsk")))` puts a
floppy in drive 1 of its Disk II, a second in drive 2, and a `(type
disk)` is its hard disk. The engine runs `hull-apple2`, hull's program
around AppleWin's core, as a child of its own; `hull-apple2` alone
speaks s-expressions on stdin and stdout, for a program that types into
it and reads its 6502, memory and screen.

| | |
|---|---|
| Install | the `hull-apple2` package from `make deb`, or `make install-apple2`: `hull-apple2` and `applewin_libretro.so`, apart from `hull` because the core is GPL-2-or-later |
| ROMs | **none of Apple's comes with it**: your own dumps, by AppleWin's file names, in `~/.local/share/hull/apple2-roms` or `(tuning (apple2 (roms DIR)))`; the model's ROM is needed, a card's missing ROM leaves the card without it |
| Models | `(tuning (apple2 (model apple2e-enhanced)))`, or `apple2`, `apple2-plus`, `apple2e`; no IIc |
| Cards | `(slot4 mockingboard)` and the rest: Video HD in slot 3; Mockingboard, mouse or Phasor in 4; Z80 SoftCard, Mockingboard, Phasor or SAM in 5; the hard disk in 7 |
| Disks | `.dsk`, `.do`, `.po`, `.nib`, `.woz` (copy protection read at bit level), `.hdv`, `.2mg`; the images never written: with `(tuning (apple2 (state DIR)))` a written disk is a copy kept there, without it the disks are write-protected |
| Screen | `(display window)`, an SDL window, the keyboard the Apple II's; without one it runs unseen |
| Joystick | the Alt keys its buttons, the Open and Solid Apple keys, and the keypad its stick, on the window and in hull-gui |
| Sound | heard with a window, and in hull-gui's view of it on a desktop; `hull exec ID -- sound` streams it |
| While it runs | `hull type ID 'RUN'`, `hull key ID ret ctrl-c`, `hull media change ID floppy NEXT.dsk`, `hull screenshot ID FILE` |
| Over ssh | `(ssh true)`: `ssh NAME.hull` shows it on your terminal, drawn by hull-tui, F12 to leave; needs the host's sshd and hull-gui |
| Watched | `hull exec ID -- view` streams its frames and takes its keys; hull-gui shows it in its Screen tab, F8 opens it as a window, and `hull-gui --play ID` |
| Refused | network, volumes, ports, any other `hull exec` |

## android-emulator — an Android phone

The mobile class is a phone: no agent of hull's, but a device reached by
adb, with a touch screen, sensors and radios. Its first engine is
Google's Android emulator from your own SDK, run as you, headless or in
its own window.

```scheme
(machine
  (backend mobile)
  (source "android:36/google_apis/x86_64")   ; the SDK's system image
  (memory "3G")
  (command "am" "instrument" "-w" "com.example.app.test/androidx.test.runner.AndroidJUnitRunner"))
```

**When you want it:** an Android app's tests run like any other
machine's: the same `hull run`, the command's output the run's and its
exit status the run's end.

**Pros**
- No root: `/dev/kvm` and the SDK you already have. hull writes the
  device itself into the machine's own directory, so nothing in your
  `~/.android` is touched, and runs an adb server of its own, so it
  never meets yours.
- `(tuning (mobile (start warm)))` boots Android once, not for every run:
  the first run saves the phone once it is up, 3 to 4 GB in
  `~/.cache/hull/phone-*`, and each later one begins there, with its own
  writes and the right time.

  | On a host at load 60 to 80 | The whole run |
  |---|---|
  | `cold`, the default | about 5 minutes |
  | `warm`, the first | 8 minutes |
  | `warm`, any later one, two at once too | under 1 minute |

  All of them have one Android ID, the saved phone's. A new image,
  emulator or setting has one saved anew; an unused one goes after 30 days.
- Booted fresh each run, its data gone with it -- or, with `(mutable
  direct)` and `(tuning (mobile (state "./phone")))`, kept there
  between runs.
- The host's GPU in a window: `(tuning (mobile (gpu host)))` renders
  on it through the emulator's translators, which need an X display, so
  with `(display window)`; `software` renders on the CPU, headless; the
  default `auto` takes the GPU wherever there is a window to render in.
- `env` and `workdir` reach the shell the command runs in; with no
  command the phone runs until `hull stop`.
- `(ports …)` at the machine's own address, as on every engine; and the
  phone's own adb there on port 5555, so a project's tools reach it:
  `adb connect ADDRESS:5555`, then `make android-install
  ANDROID_SERIAL=ADDRESS:5555`.
- `(tuning (mobile (width 1080) (height 1920) (density 420)))` gives it
  a screen of the shape you test for, and `(fold (width 832) (height
  2268))` beside an inner screen of 1768 by 2208 makes it a phone that
  folds like a Galaxy Z Fold: `hull exec ID -- emu fold`, `emu unfold`.
- `(tuning (mobile (speaker "./played.wav")))` keeps what it plays. What
  an app hears and sees is a file of yours:

  | Key | An app that uses it gets |
  |---|---|
  | `(microphone "./heard.wav")` | the file, from its beginning at each recording, played round; 16-bit PCM, mono or stereo, 8 to 48 kHz |
  | `(microphone tone)` | a steady tone |
  | `(camera "./seen.png")` | the picture, by both cameras |
  | `(camera "./seen.mp4")` | the video, played round, by both; also `.webm`, `.mkv`, `.mov`, `.avi`, `.3gp` |
  | neither | silence, and the emulator's own animated room |

  On a host whose processors are all busy a recording has gaps in it: a
  test that listens closely needs a phone with processors to itself, and
  waits a minute after its boot. A phone's own file takes no `(guaranteed
  ...)`; hull run inside a chroot machine that has it, does.

  A microphone's file needs `hull-phone-mic.dex` beside hull, a hotspot
  (below) `hull-phone-hotspot.dex` and a widget `hull-phone-widget.apk`,
  which `make` builds where `javac` and an Android SDK's build-tools and platform are.
- It comes up awake and past its swipe lock screen, as a test device;
  a phone kept with `(mutable direct)` keeps its own settings.

- `hull exec ID -- CMD` runs in the phone by adb shell, with its
  stdin, output and status: a touch is `input tap X Y`. `hull exec ID
  -- emu ...` is the emulator's console: `emu sensor set acceleration
  0:9.81:0`, `emu power capacity 42`, `emu geo fix LON LAT`, `emu sms
  send NUMBER TEXT`, `emu finger touch 1`. The other sensors go the same
  way: `gyroscope`, `magnetic-field`, `pressure`, `light`, `humidity`,
  `proximity`, `temperature` -- the last reaching an app only where it
  changes while the app listens.
- An app's widget, on the home screen:

  | `hull exec ID -- ...` | |
  |---|---|
  | `widget` | every widget there is, as `PACKAGE/CLASS` |
  | `widget PACKAGE[/CLASS] [WxH]` | stands it there, W by H dp or its own least size, and says `ready NAME X Y WIDTH HEIGHT` in pixels once its app has drawn it, for `input tap` |
  | `widget off` | takes it away; the phone's launcher is back |

  It stands on a home screen of hull's own, one widget at a time, and its
  app is told what a launcher would tell it. Not on a real phone.
- Its CPU asleep, as in a pocket, to see what an app's timers and
  connections do meanwhile:

  | `hull exec ID -- ...` | |
  |---|---|
  | `asleep SECONDS` | screen off, on battery, asleep whenever Android lets it; says `asleep 85 of 100 s, sleeps: 3`, then a line for each wake lock held at its end, and is 1 if it never slept |
  | `asleep SECONDS doze` | the same in deep Doze, in which apps' wake locks do not count |

  A phone just booted is kept awake by its first jobs, for a minute or so.
  Any other `hull exec` in the phone ends with it, and its Wi-Fi joins
  again after it. On the Android emulator, with an image without Play.
- A network that is slow, gone or foreign, to see what an app makes of it:

  | `hull exec ID -- ...` | |
  |---|---|
  | `emu network speed 50:400` | 50 kbit/s up and 400 down, or `gprs`, `edge`, `umts`, `lte`; `full` ends it |
  | `emu network delay 300` | 300 ms more, there and back; `none` ends it |
  | `emu gsm data denied` | mobile data suspended, and nothing crosses it; `home` ends it |
  | `emu gsm data roaming` | mobile data told to apps as roaming; `home` ends it |
  | `svc wifi disable` | mobile data in place of Wi-Fi; `enable` ends it |

  On the Android emulator, with an image without Play, but for the last,
  which is any phone's.

  `(network none)` in its spec gives a phone no network from its command's
  start; with `(wifi (air "house"))` beside it, that Wi-Fi and no mobile data.
- Its hotspot, as the switch in its Settings has it:

  | `hull exec ID -- ...` | |
  |---|---|
  | `hotspot NAME PASSWORD` | on, WPA2 at 2.4 GHz; says `on: ADDRESS on wlan0` once it is |
  | `hotspot NAME` | the same, open to all |
  | `hotspot off` | off, the phone's own Wi-Fi a station again |

  A vm or a board on the phone's air joins it, is given an address, and goes
  out by the phone's mobile data. On the Android emulator.
- An app goes in through hull alone, no adb needed: `hull exec ID --
  pm install -r -g -S $(stat -c %s app.apk) < app.apk`, which is what
  hull-gui's Machine > Install App does. `hull screenshot ID FILE`
  saves its screen as a PNG, the one in use on a phone that folds; `-` as
  FILE writes it to stdout.

**Cons**
- Volumes are copies, not shares: pushed in once the phone has
  booted, a `rw` one pulled back when the command ends, nothing
  deleted on either side.
- hull-gui's Screen tab shows the phone live, a click a tap, a drag a
  swipe and the keyboard the phone's, Escape its Back.
- Ports are TCP only, adb forwarding no UDP.
- A boot is about a minute.

**Caveats**
- `hull android fetch` downloads the SDK's emulator, platform-tools and
  an API 36 image into `~/.cache/hull/android-sdk`, each file held to
  the sha256 `sources.conf` pins; fetching them is accepting Google's
  SDK licence. Your own SDK, where you have one, is used first.
- `hull android fetch 35` and `fetch 29` add Android 15 and Android 10,
  `(source "android:35/google_apis/x86_64")`; any other image is a set of
  its own in `~/.config/hull/sources.conf`. Android 10's runs no ARM code,
  which is 11's and later's: it takes an app's x86_64 build.
- x86_64 images only on an x86_64 host; they run an app's ARM code
  themselves. No emulator image passes Play Integrity's device check,
  and its KeyMint is software: Cuttlefish, below, keeps its keys in a
  simulated TPM.

## cuttlefish — an Android phone with a security chip

Cuttlefish is AOSP's own virtual phone. hull runs it for what the
emulator lacks: KeyMint, Gatekeeper and the OEM lock on the TPM 2.0 its
`secure_env` simulates, so an app's keys live in a TEE and are used
there, as on a phone.

```scheme
(machine
  (backend mobile)
  (source "cuttlefish:./cuttlefish")   ; host package and images, unpacked together
  (memory "4G")
  (command "am" "instrument" "-w" "com.example.app.test/androidx.test.runner.AndroidJUnitRunner"))
```

**When you want it:** an app's tests that touch the keystore, a PIN or a
lock screen, and should meet a TEE rather than software.

**Pros**
- No root, where Cuttlefish's own packages install bridges and a group
  as root: hull gives it a namespace of its own with the taps it asks
  for, and passt behind its cellular data.
- Its keys: generated, used and checked in the TPM; a PIN enrolled and
  verified by Gatekeeper there.
- The same `hull run`, `hull exec`, ports and volumes as the emulator.

**Cons**
- Its screen is VNC's, under `(display vnc)`: hull-gui's Screen tab
  draws it, as raw frames rather than shared memory, a click a tap and a
  drag a swipe.
- Each run assembles a 17 GB disk in `~/.cache/hull`, and a boot is a
  few minutes under KVM. Cuttlefish's builds need MOVBE; on a CPU
  without it (before about 2013) KVM emulates it. Without KVM, or with
  `(tuning (mobile (accel tcg)))`, qemu emulates the CPU and a boot is a
  quarter of an hour.

**Caveats**
- `hull cuttlefish fetch` downloads a build's host package and images
  from ci.android.com into `~/.cache/hull/cuttlefish-16968706`, held to
  the sha256s `sources.conf` pins; the source is then that directory's
  `cf`. `launch_cvd` says that using the device is agreeing to Google's
  Terms of Service; hull passes that on into the run's log.
- `hull cuttlefish fetch arm64` fetches the same build's arm64 phone,
  emulated whole on an x86 machine: a boot of about 17 minutes, but the
  arm64 APK a real phone installs, run as it is.
- No key is attested on the build measured (16968706): Android takes
  attestation keys only from Google's provisioning server, and that
  build's TEE refuses to sign the request for them.

## android-device — a phone that is one

A Samsung or any other Android phone as a machine: the same file and the
same test as on an emulated phone, on the maker's own software, GPU and
hinge, which no emulator has.

```scheme
(machine
  (backend mobile)
  (source "phone:R5CT1234567")   ; its name in `adb devices`, or ADDRESS:PORT
  (mutable direct)               ; what is done to it stays done
  (command "am" "instrument" "-w" "com.example.app.test/androidx.test.runner.AndroidJUnitRunner"))
```

Or leave the file an emulated phone's and name the real one for a run:

```sh
hull run -f test.conf                       # the emulated phone
hull run -f test.conf --phone R5CT1234567   # the same test on this one
```

`--phone` stands for `(source "phone:…") (mutable direct)`, and leaves out
the emulated phone's `tuning`, `memory` and `cpus`, saying so.

| To reach | Do |
|---|---|
| a phone on a cable | Developer options, USB debugging on; answer its question once |
| one on the network | `adb pair` and `adb connect`, then its name in `adb devices` |
| Samsung's, from its Remote Test Lab | the tunnel its site gives, and the `localhost:PORT` adb then has |

**Pros**
- `hull run`, `hull exec`, `hull screenshot`, ports and volumes as on an
  emulated phone, so one test runs on both and says where they differ.
- One machine has the phone at a time; a second is refused, not mixed in.
- Your own adb and its key are used, so the phone asks once.

**Cons**
- `(mutable overlay)` is refused: hull cannot put a phone back as it was.
  Install what you test with `pm install` and remove it yourself.
- hull-gui's Screen tab shows it as a picture or two a second, the phone's
  own screenshots, taken only while the tab is open.
- No pause, and no `emu`: battery, sensors and GPS are the phone's own.

**Caveats**
- hull starts and ends your commands in the phone and nothing else: it
  does not boot, reset, unlock or clean it. A run stopped ends its command
  there too.
- A phone gone for ten seconds ends the machine.

## board — a machine that is a computer of yours

The hw class runs a machine on anything hull can reach by ssh: a dev board
on a bench, a server, or a vm standing in for either. A board is whatever its
hooks say, so hull needs no driver for any of them. They are commands in
`pools.conf`, and a test written against a pool of qemu machines runs
unchanged against a pool of boards.

```scheme
(pools
  (bench (members
    (board "rpi4-a" (address "192.168.7.21") (login "root")
           (power "pdu-switch 7/1")          ; given on, off or cycle
           (console "cat /dev/ttyUSB0")      ; its output is the machine's log
           (health "ping -c1 192.168.7.21")))))
```

```scheme
(machine (backend hw) (pool "bench") (source "dir:./rootfs")
  (command "/app/test") (env (MODE "ci")))
```

A run takes a free board: power on, wait for its sshd, its health, the tree
deployed under the board's `root`, the command run in that tree, its output
and exit status the machine's, then the tree removed and the power off. A
board that does not answer is power cycled; one that still fails is marked
broken and leaves the pool until `hull board fix NAME`. `hull board ls POOL`
says which are up. `hull exec` and `hull stop` reach the command on the board.
`(ssh true)` is the board's own sshd and its own host key: `hull ssh` logs in
to the board, and another board of the pool is another key.

**When you want it:** a test that has to meet real hardware, or a run on a
machine you already have, with the same file you use on a vm.

### What a pool holds

A pool can hold every kind at once, and never chooses one: the machine's
`(backend ...)` stays the one line that does. A software machine draws on the
pool's `(capacity N)` and its slots, a hw machine on its boards.

```scheme
(pools
  (bench (capacity 4)
    (members
      (board "rpi4-a" (priority 5) (address "192.168.7.21"))
      (board "rpi4-b" (address "192.168.7.22"))
      (board "fpga"   (priority -10) (address "192.168.7.30"))
      (slot  "gpu"    (priority -10)))))
```

| Entry | What it is |
|---|---|
| `(capacity N)` | N unnamed places for software machines, at priority 0 |
| `(board "NAME" ...)` | a computer reached by ssh, a vm included |
| `(slot "NAME")` | a named place for a software machine: one at a time on what the name stands for |
| `(deploy "CMD")` | on a board: runs on this host with the board off, given the source and where its tree must be, in place of `tar` over ssh: an image flashed, a netboot served |
| `(priority N)` | on a board or slot: the higher fills first, 0 by default; below 0 keeps an entry clear until the rest is held |
| `(by_name true)` | on a board or slot: given only to a lease that names it, however full the pool is |

- `hull reserve bench --member fpga` holds that entry, and `hull run --lease ID`
  runs on it. `--count N` adds whatever fills first, and `--kind board` keeps
  that to boards.
- `(memory "16G")` and `(cpus 8)` on a pool cap what its running machines
  declare between them. A run past that waits as for a slot, and a machine
  declaring neither is refused.
- `(spare "16G")` on a pool holds a run back while the host has not the run's
  `(memory ...)` and that much besides, whatever is using the rest.
- `hull reserve bench --for 30m` gives the lease an end. A machine still under
  it is stopped and exits 79, as it does if the lease is released.
- `hull pool ls bench` lists the entries in the order they fill, with who
  holds each.
- A machine the pool has nothing for is refused at once, status 125: a chroot
  machine in a pool of only boards, or a hw machine in a pool with none.
- A request waiting for one named entry holds up nothing else in the pool.

### One line over several hosts

A pool of hosts sends each run whole to whichever of them has a place first,
as `-H` would, every run waiting in one line, first come first served. The
line is your own core's, so the runs are yours; the hosts need nothing but
hull and your ssh login.

```scheme
(pools
  (farm (members
    (host "here" (address "local") (capacity 6))      ; this host, six at once
    (host "nas"  (address "ssh://nas") (capacity 4)))))
```

```scheme
(machine (pool "farm") (source "dir:/") (command "make" "check"))
```

```
$ hull run -f check.conf
hull: waiting for a slot of pool farm: 10 of 10 in use, place 1 in line, waited 0s
hull: pool farm placed the run on nas.2, ssh://nas
```

- A host's `(capacity N)` is how many runs it takes at once, 1 by default;
  `hull pool ls farm` lists each place, `nas.1` to `nas.4`, and who holds it.
- The place is held while `hull run` is: however it ends, killed included,
  the next in line gets it.
- On the host the run is that host's like any other: its own pools, its own
  limits, and paths meaning what `-H` makes them mean.
- `--wait D` and `--no-wait` are the line's, 75 where no place came.
- A host without what the run's `(needs (commands "clang"))` names, or one
  that does not answer, is passed over for the next; where none has it the
  run ends 69 and says so. A workload's own 69 is its own, and not run again.
- A file of several machines goes to one host whole, as long as each of them
  names the pool; `hull run -f FILE NAME` places one of them alone.
- `hull pool host farm nas ssh://nas --capacity 4` puts a host in a pool, or
  changes it, and `hull pool remove farm nas` takes it out; the rest of
  `pools.conf`, comments included, stays as you wrote it. hull-gui's Pools
  window lists each place and has the same as Add Host and Remove.

### A pool shared between people or hosts

Each user's core sees only that user's machines, so a shared bench needs one
owner for who holds what: `hull broker`. It runs as an ordinary user with no
root, and starts no machines.

```sh
hull broker /srv/hull-broker      # pools.conf beside it; the directory's group may ask, and must not write
```

```scheme
; on each client: the same pool, its boards described here
(pools
  (bench (broker "ssh://pool@bench-host/srv/hull-broker")
    (members (board "rpi4-a" (address "192.168.7.21") (power "pdu-switch 7/1")))))
```

```
# authorized_keys of the broker's account: a key is a holder, with no shell
command="hull broker-dial --dir /srv/hull-broker --as alice",restrict ssh-ed25519 AAAA...
```

Specs and commands stay as they were: `(pool "bench")`, `hull reserve`,
`hull pool ls`. What makes it safe across a network:

- **Hull opens no port.** Everything goes over ssh, so keys, encryption and the
  host's identity are OpenSSH's. Nothing prompts, and a dead link ends.
- **A broker cannot run anything on a client.** It only says who holds what;
  how to reach a board stays in each client's own file.
- **A lost connection frees nothing.** A board is never given to two. The client
  retries until the broker hears the machine is over, and a client gone for good
  shows in `hull lease ls` for the broker's account to release.
- **A grant is heard before it counts.** A client answers a grant before it acts
  on it, and one nobody answers goes back, so a request waiting in line on a link
  that died cannot hold a board for good.
- **No clocks are compared.** A lease's end reaches a client as seconds left, and
  a machine under it stops with status 79.
- **Only a lease's holder can end it,** and one holder can take only a quarter of
  what a broker keeps.

## policy.conf — which engine a class means here

`(backend vm)` says what a machine is. Which engine serves it is the host's, in
`~/.config/hull/policy.conf`, so a host with no KVM needs no spec edited:

```scheme
(policy (default (vm virtualbox)))
```

## Designed, not written

- **vmware**: a full-profile vm engine for hosts where that hypervisor is
  what is there, through a block image built from the tree.
- **hyperv**: the Windows-host slot, reserved so that Windows support
  arrives as an engine.
## Choosing one

| You need | Use |
|---|---|
| speed, a build step, a test of user-space code | chroot |
| your own kernel, modules, sysctls, netns, an init system | vm |
| several machines on a wire of their own | chroot or vm, with `(segments …)`, mixed freely |
| a test that waits for its server to be up | `(after server)` on it, `(ready (port 5432))` or `(ready (command …))` on the server |
| a run that ends with its test, the servers stopped | `(ends_run true)` on the test's machine |
| a vm, on a host with no KVM | emu |
| software written for DOS | dos |
| exactly what docker gives, on a host that has it | docker |
| to keep a machine running after its terminal closes | any, with `(on_disconnect keep)` |

`hull doctor` reports what this host gives a user, each setting that is
missing with the one-time line an administrator would run, and exits 1
only where user namespaces or a runtime directory cannot be had, so a CI
job can run it first.

# Reaching a machine

- **A stable address.** Each machine has `127.107.x.y`, derived from its
  name and the same on every backend, with its declared ports on it.
- **A name.** `web.hull` resolves to it for every program on the host,
  once the NSS module is installed (below).
- **SSH.** `hull ssh web` opens a shell in any machine, whether or not it
  runs sshd. `hull ssh-config` adds a `Host *.hull` block to
  `~/.ssh/config`, so `ssh`, `scp`, `rsync` and an editor's remote mode
  reach `web.hull` directly.
- **ps, exec, logs, attach, stats, pause, unpause, stop, kill.** The
  same commands on every backend.
- **A service.** `hull systemd` writes a user unit that runs a machine
  under the user's own systemd.

## Benchmarking — a result the host's load does not move

A benchmark of *your program* is only worth something if running it again
gives the same number. On a shared host it does not: other people's
builds, a test suite on the next core, a disk being flooded, the CPU
dropping out of turbo because its neighbours are busy. Hull gives a
machine whose result stays put, so a change in the number is a change in
your program.

```
(machine (source "dir:./tree") (backend chroot)
         (benchmark (cpus 2) (memory "1G"))
         (command "./my-benchmark"))
```

That machine gets, while it runs:

- **2 CPUs of its own.** No other process on the host is scheduled on
  them (a cpuset partition). Whole cores first, both on one NUMA node.
  A vm or emu machine gets as many vCPUs, unless it says `(cpus N)`.
- **Its memory from that node, kept and never swapped**: `memory.min` of
  1G, `memory.swap.max` 0.
- **Its disk ahead of the rest**: the kernel's `io.cost` on, the machine
  weighted above everything else, off again when it ends.
- **Its CPUs held quiet**, where the host's owner has allowed it (below):
  no deep idle states on them, so no wake-up latency, and every
  interrupt that can move routed elsewhere.
- **Its instructions and cycles counted** by the hardware's counters,
  under the same permission.
- **A record of what it ran under**, on stderr as it starts and as it
  ends:

```
hull: benchmark: CPUs 9,21 alone, memory from node 1, kept and not swapped; deep idle not held off, 71 interrupts may land on them; 3327-3331 MHz now, at most 3066, governor userspace; host load 14.47
hull: benchmark: over 10.0 s its CPUs took 14603 interrupts (1454 a second), were throttled 0 times, ran at 3332-3332 MHz at the end; not counted; host load 15.09
```

Those two are from the ml350, whose owner has not yet allowed the hold:
its CPUs were not held quiet, took 1454 interrupts a second, and nothing
was counted. Allowed, the first line says `deep idle held off` and how
few interrupts can still reach the CPUs, and the second `counted N
instructions in M cycles`.

If the hardware throttled its cores for heat during the run, the end line
says `THROTTLED, the result is not comparable`.

### Two tiers: real time, or counted instructions

| | `(benchmark (cpus 2))` | `(benchmark (cpus 2) (clock instructions))` |
|---|---|---|
| Runs on | chroot, vm or emu | emu only (`(backend emu)`, the host's own arch too) |
| Speed | native | emulated, some 7 times slower here |
| Real networks, real devices | yes | no: the machine's time is virtual |
| What moves its result | the memory bus, turbo (which the platform's firmware may own) | almost nothing: its clock is its count of instructions |
| The same number on another host | no, a time is the host's; its counted instructions are, for the same binary | yes |

The second runs the machine under qemu with `-icount`: the guest's clock
advances one nanosecond per instruction executed and never runs ahead
while it waits, so a program that times itself reads the same time
however loaded the host is, and on any host. Keep its files in its
memory (a `(scratch ...)` tmpfs, or what it reads once and keeps): a disk
read finishes at whatever virtual time the host took to answer it.

**Measured** on dl180g6-01 at a load average of about 50 (other people's
compiles), 2026-12-23, with `make check-quiet`: a fixed piece of work,
units a second, quiet and while the host's other CPUs spin, while 16 of
your own machines spin beside it, and while every CPU streams memory:

| Machine | Quiet | Spin | Crowd | Memory | Worst change |
|---|---|---|---|---|---|
| `(benchmark (cpus 2) (clock instructions))`, emu | 1655 | 1650 | 1652 | 1649 | 0.4% |
| `(benchmark (cpus 2))` | 5163 | 5188 | 5178 | 5090 | 1.4% |
| `(cpus 2)`, an ordinary machine | 5843 | 5665 | 5793 | 5659 | 3.1%, its 1 ms sleeps 6 ms late |

On the ml350, a different host at a load of 50, the emulated benchmark
read 1649 to 1655.

### What the host's owner sets up, once

The partition and the hold are root's to give; hull asks `hull-root`,
installed setuid by `make install-root`, which does them only for users
the owner lists:

```
# /etc/hull/users -- the CPUs and memory a user's machines may hold
ann cpus=4 memory=8G
# /etc/hull/root.conf -- what hull-root may do for them
ann * guaranteed.cpus
ann * benchmark.cpus
```

`guaranteed.cpus` gives the CPUs, memory and disk. `benchmark.cpus` adds
the hold and the counters; without it a benchmark still runs, and its
start line says `deep idle not held off` and how many interrupts may land
on it, and its end line `not counted`. Everything is put back when the
machine ends.

### Not yet

- The frequency: on servers whose firmware controls the clock (HP's
  pcc-cpufreq here), turbo still moves a real-time result with how busy
  the other cores of its socket are. The counted cycles and instructions
  do not move.
- The memory bus and shared caches are the host's: a neighbour streaming
  memory costs a real-time benchmark a little (1.4% above).
- A benchmark's time across different hosts: only the emulated tier
  gives one number everywhere.

`(guaranteed (cpus N) (memory SIZE))` remains for a test that needs the
resources but is not measuring: an audio test's deadlines, a timeout
that must not fire because the host is busy.

## What ran, and how it ended

`hull runs` shows each machine running, whose it is and for how long, and
the last twenty that ended, with their status and why where they did not
end by themselves: stopped, at their time limit, or their asker gone.

```
$ hull run --label tree=hydra --label what="make check"
$ hull runs
ID                   STATE                  TIME    AGO     CPU    MEMORY DISK      WHAT
hydra                running                4m12s           31m02s 5210M  903/8192M tree=hydra what=make check
situ                 124 time limit         30m00s  8m03s   28m51s 811M             tree=situ what=make check
```

MEMORY is the most it has had, and DISK the same of its `(scratch ...)`,
looked at every ten seconds.

A label is any name and value, `--label` or `(labels (tree "hydra"))` in
the file; `hull runs --label tree=hydra` shows those runs alone, `--all`
the newest 500, `--summary` is one line for a status bar, and `--json`
gives them to a program. A reboot forgets
them.

hull-gui has the same as a window to leave open, Pools, then Runs:
grouped by any label, with each run's usual time beside its own, and
other hosts' runs among them where it is given their `ssh://` address.

## Another host

`hull -H ssh://user@host/srv/app run` runs the file here on a core
there, over ssh and your ssh keys: hull needs only to be installed at the
far end, whose core it starts. `/srv/app` is what the file's relative
paths mean there, the directory you `rsync`ed. `HULL_HOST` says the same
for a whole shell, and `ps`, `exec`, `logs` and `stop` go with it.

Commands to a host share an ssh connection, kept a minute past the last, and
take a second where eight are running, so a script may ask as often as it
likes and start as many at once; `HULL_SSH_CONTROL=` turns that off. A
pool's broker is dialled by a login of its own, so that one out of reach
is 75 at once.

**Over [fuzznet](https://github.com/funklord/fuzznet)** where there is no
ssh to the host, or no account to give out: `hull -H fuzznet://nas/srv/app
run`, with the package `hull-fuzznet` at both ends.

| Once, at | |
|---|---|
| both | `hull-fuzznet serve`, left running |
| both | `hull-fuzznet address ADDRESS`, where the other finds it |
| `nas` | its firewall lets its node's UDP port in: 6280, unless that was taken |
| `nas` | `hull-fuzznet invite`, which prints a code |
| this host | `hull-fuzznet join CODE` |
| `nas` | `hull-fuzznet permit HOST`: until then, nobody may use its hull |

**One firewall opened is enough**, that of the host that invites: a
firewall lets in what answers its own host, and the one that joined asks
first. Either may then use the other's hull, where it is permitted.

`hull-fuzznet hosts` lists who answers. `images`, `pull` and `build` act on
the far host's store, as over ssh.

**Files of this side for a run there**, with nothing left on either disk:
the machine waits for them on a pipe of its own, and they go in by `hull
exec`. With `run.conf`

```scheme
(machine (source "dir:/") (hostname "there") (network none)
  (security (readonly_root true))
  (scratch (size "8G") (paths "/home" "/tmp" "/var/tmp" "/dev/shm" "/run"))
  (command "/bin/sh" "-c"
    "mkfifo /run/go; mkdir /home/src; read go < /run/go; cd /home/src; exec make check"))
```

```
hull -H ssh://nas run -f run.conf &
until hull -H ssh://nas exec there -- test -p /run/go 2> /dev/null; do sleep 0.2; done
tar -cf - . | hull -H ssh://nas exec there -- sh -c 'tar -oxf - -C /home/src && echo go > /run/go'
wait $!
```

With `(stdin true)` in the machine the tree goes in by the run itself,
`tar -cf - . | hull -H ssh://nas run -f run.conf`, its command `/bin/sh -c`
`"tar -oxf - -C /home/src && cd /home/src && make check"`.

The command's output, errors and status are `hull run`'s here, and where
`hull run` is killed the machine there goes with it.

**The first host with room:** with a pool of the same name on each, its
capacity what that host should carry at once, `--no-wait` ends a run 75
where the pool is full, and a host that cannot be reached is 69 within
about ten seconds, as is one without what the run's `(needs (commands
"clang") (packages "libopus-dev"))` names, so a caller tries the next:

```
for host in nas ml350; do
        hull -H "ssh://$host" run --no-wait -f run.conf; status=$?
        [ "$status" = 75 ] || [ "$status" = 69 ] || break
done
```

## A window, or the same on a terminal

![hull-gui listing three machines -- board and winxp on qemu-pc, web on chroot -- with web's plan in the Details tab: each field of its hull.conf and whether the engine runs it natively or emulates it](doc/screenshot/hull-gui.png)

`make gui` builds `hull-gui`, a manager in the shape of VirtualBox's:

- the machines you added, a `hull.conf` each, those in folders of their
  own in `~/hull`, and every machine the core runs, whoever started it;
- the machines of other hosts beside them, named under Machine > Other
  Hosts and asked over your ssh keys: their state, output and use, Stop,
  Power Off, Pause and a Terminal from here, and Open Its Host for a
  window on that host with everything else;
- each one's plan, state, address, output and what it spends, and its
  screen in a tab beside them;
- Start, Stop (the PC's power button, Power Off offered when its guest
  takes long), Save State, Power Off, Pause, Resume and a Terminal into
  it;
- New -- a PC of a new disk and its installer disc among them -- Import
  of a VirtualBox or VMware machine or appliance into `~/hull`, Export
  Appliance back out, Settings for its hardware, firmware, disks, boot
  order, ports and shared folders, Snapshots of it stopped or running,
  Clone, and Remove with its files to the trash, as VirtualBox's manager
  does.
- phones too: New offers the Android system images and Cuttlefish
  sets this host has, Settings their screen's size and density, and
  for a running one Install App puts an `.apk` on it and Take
  Screenshot saves its screen;
- a machine New or Settings would write with a field its engine does
  not take is refused there, by `hull plan`, rather than at Start.

It is a frontend of the same core as the CLI, and starts machines with
`hull run`. The same window draws on a terminal with
`hull-gui --tui`, through qtty, so a host with no display gets the
same manager over ssh.

# Images, when you want them

The store is optional, and a machine never needs it: `dir:` is a source
on its own. When you want it:

```sh
hull pull debian:13                  # any OCI registry, as the user
hull load saved.tar                  # what docker save wrote, no registry
hull pull --arch arm64 debian:13 deb-arm/13   # another arch's, run on chroot translated
hull build -f build.conf app/1       # steps, each cached by what it was made from
hull build --check -f build.conf app/1   # rebuild and compare: is it reproducible?
hull push app/1 registry.example/app:1
hull materialize app/1 ./rootfs      # a stored tree back to a plain directory
hull commit ./rootfs app/2
hull diff app/1 app/2
hull images                          # what the store holds
hull tag app/2 app/latest
hull manifest show app/2             # a tree as readable text, an entry a line
hull gc
```

- Layers may be gzip, zstd or plain tar.
- Behind a proxy, `https_proxy` (or `HTTPS_PROXY`) names it, as for
  docker: `http://[USER:PASSWORD@]HOST:PORT`. `no_proxy` lists names to
  reach directly, and loopback is never proxied. The kernel, sshd and
  other fetches go the same way.

A disc becomes plain files the same way, and comes back byte for byte:
`hull media import game.iso cd/` writes the disc's tree to `cd/files`, and
everything a tree cannot hold to `cd/quirks`, found by diffing rather than
written by hand. A raw `.cue` and its `.bin` files work too, audio tracks
becoming WAVE files, and so does a disk: a floppy or volume of FAT, ext2,
ext3 or ext4, or a partitioned disk of them, its files read out and the
rest kept as the patch. A virtual machine's qcow2, VMDK, VDI, VHD or VHDX
disk is taken as the raw disk it holds, and comes back as that raw disk. `hull media verify cd/` checks it against the
original's hash; `hull media export cd/ game.iso` reassembles it; and DOSBox
runs the collection as it is, as `(media (medium (type cdrom) (source
"dir:./cd")))`, and a floppy's the same way, what DOS writes to `A:`
going back into its files. An image hull does not understand is still kept exactly, as
one blob.

`hull up` runs a `Vagrantfile` too, reading its declarations and refusing
any Ruby by line rather than embedding an interpreter; `hull vagrant box add
NAME FILE` makes a box's disk a stored tree.

`hull import Dockerfile` prints the same image as a `(build …)` form, every
stage of a multi-stage file included, and
`hull import docker-compose.yml` a `(machines …)` file, each saying what
it could not translate. `hull up` runs a compose file in place, with no
conversion step: it reads `compose.yaml` or `docker-compose.yml` from the
directory, pulls the images the store has not, as `docker compose up`
does, puts each network's services on a segment where they find each
other by name, starts each once what it `depends_on` is up -- healthy
where a healthcheck says so, ended where it must complete first -- and
says on stderr what it left out.

| Compose's | In hull |
|---|---|
| `command:` | what the image's entrypoint is given, `(arguments …)` in a `hull.conf` |
| a secret or config with a `file:` | that file, read-only, at `/run/secrets/NAME` or `/NAME` |
| a named volume | a directory under `~/.local/share/hull/compose/PROJECT`, the same one whichever engine runs it |
| `up -d`, then `down` | `hull up -d`, which returns once every service is up, and `hull down`; named volumes stay |
| `compose.override.yaml`, or `-f a -f b` | laid over the first by compose's rules |
| `up --exit-code-from NAME`, `--abort-on-container-exit` | the same flags; `(ends_run true)` in a `hull.conf` |
| a `HEALTHCHECK` in a Dockerfile it builds | the service's, where the file gives none; a pulled image's is not kept, and a wait for it is said |
| anchors, `<<`, `extends` in the same file, long forms | read |

A database owns its data's files, by a uid of your subordinate range, so
`rm` cannot remove them: a machine can, with the directory as a volume.

A machine whose source names a stored tree runs it, taking the image's
command, workdir and environment where the machine gives none of its own.
Packages go into an image as a build step:

```scheme
(build
  (base "debian:13")
  (steps
    (step (name "tools")
          (network true)
          (run "apt-get update && apt-get install -y --no-install-recommends iproute2 kmod"))))
```

A build step has no network unless it says `(network true)`, and
`apt-get update` exits 0 when it cannot fetch, so a step without it finds
only the packages some earlier cache knew. Steps map your subordinate id
range, so packages keep their own system users; on a host that gives
you none, apt wants `-o APT::Sandbox::User=root`.

# Building

A C11 compiler, Python 3, situ's `situc` 1.26 or later (the `situc`
package), and the development files of what `hull pull` and the fetches
link: `libssl-dev`, `zlib1g-dev`, `libzstd-dev` and `liblzma-dev` on
Debian. `make test` also runs the `zstd` program. The build stops, saying
so, where `situc` is missing or older; `SITUC=` and `SITU_RUNTIME=` name a
situ checkout instead.

```sh
make         # build/hull and its agent
fmake        # ./hull and ./hull-agent, as fmake.toml describes; fmake 1.01 or later
fmake libnss_hull  # ./libnss_hull.so, the NSS module, as make nss
make check   # the style gate, the situ contracts, then the tests
make check-qemu    # the vm and emu engines, booting real guests
make check-virtualbox  # a machine under VirtualBox, inside a vm
make check-flip    # one project, unchanged, on chroot, vm, emu and docker
make check-docker  # the docker adapter, against the daemon
make hooks   # install the commit-msg hook
make install PREFIX=~/.local   # hull, its agents, kernel and hull-gui; /usr/local by default
make deb     # Debian packages of hull and hull-gui, into build/deb
make screenshots   # the picture above, from this build, into doc/screenshot
```

`make install` puts hull and what it reads beside itself in
`PREFIX/libexec/hull`, with `PREFIX/bin/hull` linking there, and, where
Qt is, hull-gui with its menu entry and icon; `make uninstall` removes
exactly those.

`web.hull` and every other machine's name resolve, for any program on
the host, once `build/libnss_hull.so.2`, which `make nss` builds, is
installed. That is the one step that needs root:

```sh
sudo make install-nss   # into /usr/lib/<multiarch>/
```

then add `hull` to the `hosts:` line of `/etc/nsswitch.conf`, before
`dns`, as in `hosts: files hull dns`.

On a host that restricts unprivileged user namespaces (Ubuntu 24.04), a
profile lets hull make them without turning the restriction off for
everything; `hull doctor` says whether you need it. The Debian package
installs and loads it for its own hull. Built from source, it attaches to
the hull binary by path, so point it at yours:

```sh
sudo make install-apparmor HULL_BIN=./build/hull   # into /etc/apparmor.d/
sudo apparmor_parser -r /etc/apparmor.d/hull
```

# More

`project.md` is the design and the record of what is built and measured,
including the `hull.conf` schema reference in its appendix J; its section
12, *Adopting hull for testing*, says on what terms another project can
rely on it today. `hull_engine.h` is the C interface engines implement.
