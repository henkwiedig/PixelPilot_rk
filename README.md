# PixelPilot_rk
> [!IMPORTANT]
> Warning, this is an experimental project.
>
> Use this software at your own risk.

## Introduction

WFB-ng client (Video Decoder) for Rockchip platform powered by the [Rockchip MPP library](https://github.com/rockchip-linux/mpp).
It also displays a simple LVGL based OSD that shows the bandwidth, decoding latency, and framerate of the decoded video, and wfb-ng link statistics.

Additional features:
- **GPU color correction** — live linear color transform applied to video and OSD via EGL/GLES2 (configurable gain/offset, e.g. for FPV color grading)
- **DVR re-encoding with OSD overlay** — records video via Rockchip MPP hardware encoder with the OSD blended in; supports live bitrate, FPS and codec changes
- **Frame pacer** — feeds the re-encoder at a steady target FPS, dropping excess frames or repeating the last frame as needed
- **Image flip** — upside-down display support via DRM
- **GSMenu** — on-screen ground station control menu for live air-unit and link settings

This project is based on a unique frozen development [FPVue_rk](https://github.com/gehee/FPVue_rk) by [Gee He](https://github.com/gehee).

Tested on RK3566 (Radxa Zero 3W) and RK3588s (Orange Pi 5).

## Installation

It can be installed as a binary DEB package or built from source.

### DEB package

Currently we have packages for Debian Bullseye (11) and Bookworm (12).
First you need to add a repository that contains `wfb-ng` dependency

```
curl -s https://apt.wfb-ng.org/public.asc | sudo gpg --dearmor --yes -o /usr/share/keyrings/wfb-ng.gpg
echo "deb [signed-by=/usr/share/keyrings/wfb-ng.gpg] https://apt.wfb-ng.org/ $(lsb_release -cs) master" | sudo tee /etc/apt/sources.list.d/wfb-ng.list
sudo apt update
```

Also make sure Radxa's repositories are enabled:

```
keyring="keyring.deb"
version="$(curl -L https://github.com/radxa-pkg/radxa-archive-keyring/releases/latest/download/VERSION)"
curl -L --output "$keyring" "https://github.com/radxa-pkg/radxa-archive-keyring/releases/download/${version}/radxa-archive-keyring_${version}_all.deb"
dpkg -i $keyring
```

Bookworm:
* https://radxa-repo.github.io/bookworm/
* https://radxa-repo.github.io/rk3566-bookworm

```
tee /etc/apt/sources.list.d/70-radxa.list <<< "deb [signed-by=/usr/share/keyrings/radxa-archive-keyring.gpg] https://radxa-repo.github.io/bookworm/ bookworm main"
tee /etc/apt/sources.list.d/80-radxa-rk3566.list <<< "deb [signed-by=/usr/share/keyrings/radxa-archive-keyring.gpg] https://radxa-repo.github.io/rk3566-bookworm rk3566-bookworm main"
```

Bullseye:
* https://radxa-repo.github.io/bullseye/ (bullseye and rockchip-bullseye)

```
tee /etc/apt/sources.list.d/70-radxa.list <<< "deb [signed-by=/usr/share/keyrings/radxa-archive-keyring.gpg] https://radxa-repo.github.io/bullseye/ bullseye main"
tee /etc/apt/sources.list.d/80-rockchip.list <<< "deb [signed-by=/usr/share/keyrings/radxa-archive-keyring.gpg] https://radxa-repo.github.io/bullseye rockchip-bullseye main"
```

Then download the latest `.deb` package from "releases" section on Github and install it:

```
sudo apt install ./bookworm_pixelpilot-rk_*_arm64.deb
```

Configuration files are:

* `/etc/pixelpilot/pixelpilot.yaml` - GPIO settings etc
* `/etc/pixelpilot/osd_config.json` - OSD configuration
* `/etc/default/pixelpilot` - systemd overrides / command line parameters

### Build from source

Build on the Rockchip linux system directly.

#### Install dependencies

- drm, png, mpp, logging, json, msgpack, gpiod, yaml-cpp

```
sudo apt install libdrm-dev libpng-dev librockchip-mpp-dev libspdlog-dev nlohmann-json3-dev libmsgpack-dev libgpiod-dev libyaml-cpp-dev
```

- EGL/GLES2 and RGA (required for GPU color correction and DVR re-encoding)

```
sudo apt install libegl-dev libgles2-mesa-dev libgbm-dev librga-dev
```

- gstreamer

```
sudo apt install libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev
```

#### Build Instructions

Build and run application in production environment:

```
git clone https://github.com/OpenIPC/PixelPilot_rk
cd PixelPilot_rk
git submodule update --init
cd ..
```

```
cmake -B build
sudo cmake --build build --target install
build/pixelpilot
```

Build and run application for debugging purposes:

```
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
build/pixelpilot --osd
```

Build and run gsmenu SDL simulator locally
```
./sim.sh
```
Simulator has w,a,s,d,Enter input (arrow keys work too; x / Esc cancels moving a widget).
Press t to toggle drone detection, r to toggle recording.

The simulator runs the real OSD on top of a background picture, fed by fake facts (link, video,
system and telemetry values), so OSD layouts and the OSD editor can be tried on the PC. It needs
nlohmann-json (`sudo apt install nlohmann-json3-dev`, or `-DNLOHMANN_JSON_INCLUDE_DIR=<dir>`).
Options: `--osd-config <file>` (default: a copy of `config_osd.json` in
`/tmp/pixelpilot_sim_osd.json`, so saving doesn't touch the repository), `--assets <dir>` (icons,
default `./src/icons`) and `--res WxH` (default 1920x1080).

### Build from source for arm64

To build it on a non-ARM host machine, it is possible to build with QEMU emulator.

```
sudo apt-get install qemu-user-static
```
and then either build the binary (use `BUILD_TYPE=debug` to build debug version):

```
make qemu_build DEBIAN_CODENAME=bullseye
ls -l pixelpilot
```

or build .deb package:

```
make qemu_build_deb DEBIAN_CODENAME=bookworm
ls -l pixelpilot-rk_*.deb
```

## Usage

Show command line options:
```
pixelpilot --help
```

### OSD config

OSD is set-up declaratively in `/etc/pixelpilot/config_osd.json` file (or whatever is set via `--osd-config`
command line key). It can also be edited on the ground station itself, see [OSD editor](#osd-editor).
A widget whose config is invalid is left out (with an error in the log and a ⚠ in the editor)
instead of stopping PixelPilot; prefixing a widget's `type` with `---` switches it off.

Typical OSD config looks like:

```json
{
    "format": "0.0.2",
    "assets_dir": "/usr/share/pixelpilot/",
    "widgets": [
        {
            "type": "IconTplTextWidget",
            "name": "Thermal sensors",
            "x": 10,
            "y": 60,
            "icon_path": "device_thermostat.png",
            "template": "CPU: %.0f°C, GPU: %.0f°C",
            "facts": [
                {"name": "os_mon.temperature",
                 "tags": {"name": "soc-thermal"},
                 "convert": "x / 1000"},
                {"name": "os_mon.temperature",
                 "tags": {"name": "gpu-thermal"},
                 "convert": "x / 1000"}
            ]
        },
        ....
    ]
}

```

A widget's `x` / `y` is where it sits on the screen, in pixels:

* a number: `>= 0` counts from the left / top edge, negative from the right / bottom one
  (`-1` is the last pixel), so `"x": -200` stays 200 px from the right edge on any screen size;
* or a string `"<anchor>"`, `"<anchor>+N"` or `"<anchor>-N"`, with the anchor `left`, `center` or
  `right` for `x` and `top`, `center` or `bottom` for `y`: `"x": "right-200", "y": "center-70"`
  keeps a widget 200 px from the right edge and 70 px above the middle, at 1080p as at 720p.
  `"right-200"` is the same as `-200`; `center` exists only in this form.

Layouts are written for the medium OSD size. GS > System Settings > Display > OSD Size (or
`--osd-size small|medium|large`) scales the whole OSD at once: the text font (16 / 20 / 26 px),
icons, box and chart sizes, and every distance from a widget's anchor, so a layout keeps its
shape. The flight controller's MSP OSD and full-screen widgets keep their size.

A second layout for developer mode can sit next to the `--osd-config` file: `osd-developer.json`
beside `osd.json` (any `<name>.json`: `<name>-developer.json`). Switching developer mode on in the
menu (or starting with `--developer`) shows it, switching it off goes back; without such a file the
OSD stays as it is. The OSD editor edits whichever of the two is showing.

OSD is described as an array of widgets which may subscribe to fact updates (they receive each fact
update they subscribe to) and those widgets are periodically rendered on the screen (in the order they
declared in config). So the goal is that widgets would decide how they should be rendered based on
the values of the facts they are subscribed to. If widget needs to render not the latest value of the
fact, but some processed value (like average / max / total etc), the widget should keep the necessary
state for that. There is a helper class `MovingAverage` that would be helpful to calculate common
statistical parameters, but you'd need to implement the widget in C++.

Each fact has a specific datatype: one of `int` (signed integer) / `uint` (unsigned integer) /
`double` (floating point) / `bool` (true/false) / `string` (text). Type cast is currently not
implemented, so it is important to use the right type in the widget code and templates.

When widget subscribes to a numeric fact, it can specify a conversion formula where `x` is the
value of the fact and various floating-point operations can be performed on it: `+` / `-` / `/` / `*`,
operator precedence is standard, but parentheses can be also used: `"convert": "x / 1000 + 128"`.
Conversion always alters type of the fact to `double` (float) and appends `.converted` to its name.

Facts may also have tags: a set of string key->value pairs. Widget may filter facts by tags as well as by name.
Currently there are several generic OSD widgets and several specific ad-hoc ones. There are quite a
lot of facts to which widgets can subscribe to:

| Fact                           | Type | Description                                                               |
|:-------------------------------|:-----|:--------------------------------------------------------------------------|
| `dvr.recording`                | bool | Is DVR currently recording?                                               |
| `video.width`                  | uint | The width of the video stream                                             |
| `video.height`                 | uint | The height of the video stream                                            |
| `video.displayed_frame`        | uint | Published  with value "1" each time a new video frame is displayed        |
| `video.decode_and_handover_ms` | uint | Time from the moment packet is received to time it is displayed on screen |
| `video.decoder_feed_time_ms`   | uint | Time to feed the video packet to hardware decoder                         |
| `gstreamer.received_bytes`     | uint | Number of bytes received from gstreamer (published for each packet)       |
| `osd.custom_message`           | str  | The custom message passed via `--osd-custom-message` feature              |
| `os_mon.wifi.rssi`             | int  | rssi as reported from /proc/net/`<driver>`/`<interface>`/trx_info_debug   |
| `os_mon.wifi.temperature`      | int  | RF chip temperature, degrees C, from /proc/net/`<driver>`/`<interface>`/thermal_state |

The `os_mon.wifi.*` facts are only published in APFPV mode (in WFB mode the same data comes from
wfb-ng as `wfbcli.*`). They are read from the proc interface of the Realtek drivers - every
`/proc/net/rtl*` directory is scanned, so all card families (rtl88x2eu, rtl88x2cu, rtl88x2bu, ...)
are covered; cards whose driver has no `thermal_state` simply publish no temperature.
Both are tagged with `interface` (eg `wlx0013eff604e2`) and `adapter`, plus `type`
(`rssi_a`/`rssi_b`/`rssi_percent`/`connected`) for the rssi and `rf_path` (`0`/`1`) for the
temperature. `adapter` is the index of the card among all adapters found, counted from 0 in
interface-name order - bind widgets to it (`{"adapter": "0", "type": "rssi_a"}`) rather than to the
MAC-derived interface name, which differs per ground station. Note that the index of a card changes
when other adapters are plugged in or removed. Temperature is sampled every 10 seconds, because
reading it makes the driver trigger an ADC conversion on the RF chip.

An adapter that is not associated (no drone yet, drone powered off) publishes `connected` = 0 and
`-1` for every rssi value, so a bar bound to it disappears instead of freezing at the last value it
saw. `-1` is outside the 0..100 percentage range that `IconSelectorWidget` configs cover, so it
hides by default; add a range for it (`{"range": [-1, 0], "icon_path": "no_signal.png"}`) to show an
explicit "no signal" icon instead. If an adapter is unplugged entirely, its facts are dropped back
to undefined, which hides the widget as well.

In Artosyn (AR8030) mode the link figures come from the ground's `ar8030-lifecycled`
(`GET http://127.0.0.1:8899/api/v1/link`, polled every 500 ms by `src/gsmenu/lifecycled_link.c`
over plain HTTP - no AR8030 library needed), which reads them from the chip's `BB_GET_1V1_INFO`:

| Fact                   | Type   | Description                                                            |
|:-----------------------|:-------|:-----------------------------------------------------------------------|
| `ar8030.signal_level`  | int    | 0..4 signal bars, 0 = no link (see below)                              |
| `ar8030.rx.snr_db`     | double | receiver SNR, dB (`10 * log10(snr / 36)`)                              |
| `ar8030.rx.gain`       | int    | receiver AGC gain per antenna path - what the stock UI shows as "RSSI" |
| `ar8030.rx.ldpc_err`   | int    | share of frames with LDPC decode errors, x10000                        |
| `ar8030.tx.mcs`        | int    | TX MCS, raw chip value (the stock UI shows it minus 2)                 |
| `ar8030.tx.chan`       | int    | TX channel, index into the chip's channel table                        |
| `ar8030.tx.freq_mhz`   | int    | TX frequency, MHz                                                      |
| `ar8030.tx.power`      | int    | TX power target, chip dBm                                              |
| `ar8030.tx.bandwidth_mhz` | string | TX bandwidth, MHz as text (`20`, `2.5`, ...), so `%s` shows it as is |
| `ar8030.distance_m`    | int    | link distance, metres (the chip's ranging, as the stock UI's "%1m")    |

All but `signal_level` and `distance_m` are tagged `side` = `ground` or `air`; `rx.gain` additionally `path` =
`a`/`b`. So `ar8030.rx.snr_db{side=ground}` is the video downlink as received on the goggles and
`{side=air}` the uplink as received by the air unit (the stock UI's G-SNR / S-SNR), and
`ar8030.tx.mcs{side=air}` / `ar8030.tx.bandwidth_mhz{side=air}` are the video's MCS and bandwidth
(the ground's chip steps the bandwidth while the air unit's setting is `auto`). `signal_level` mirrors the stock UI's bars: from the
video MCS (minus 2) `< 3` -> 1, `3..4` -> 2, `>= 5` -> 4, or 3 while the ground sees frame errors.
The facts are only published in Artosyn mode; without a link only `signal_level` = 0 remains and
the per-side facts are dropped to undefined, so widgets hide (`IconSelectorWidget`) or show `?`
(template widgets - use `"hide_when_undefined": true` to hide them too).

With `ar8030-transport-rx` as the source, every access unit carries a timing SEI (capture time of
the frame on this machine's clock, see `src/timing_sei.h`). PixelPilot follows each frame through
the decoder to the page flip and publishes, as averages over 200 ms:

| Fact                                        | Type   | Description                                                      |
|:--------------------------------------------|:-------|:-----------------------------------------------------------------|
| `video.latency.capture_to_display_ms`       | double | sensor capture to start of scan-out (flip event vblank)          |
| `video.latency.capture_to_display_max_ms`   | double | worst single frame of the last second                            |
| `video.latency.air_ms`                      | double | capture to frame reassembled on the ground                       |
| `video.latency.encode_ms`                   | double | capture to encode done (from the waybeam sidecar)                |
| `video.latency.link_ms`                     | double | `air_ms` minus `encode_ms`                                       |
| `video.latency.ground_ms`                   | double | reassembled to scan-out                                          |
| `video.latency.pipeline_ms`                 | double | reassembled to fed to the decoder (RTP, GStreamer)               |
| `video.latency.decode_ms`                   | double | fed to the decoder to decoded frame out                          |
| `video.latency.display_ms`                  | double | decoded frame out to scan-out                                    |
| `video.latency.sync_uncertainty_ms`         | double | bound of the air/ground clock mapping (`air`/`ground` split only)|
| `video.frames_lost`                         | uint   | frames that never reached the ground whole                       |

`pipeline`, `decode` and `display` are measured on the goggle's own clock only. The facts are
averaged rather than published per frame on purpose: a widget redrawn at the display frame rate
copies the whole OSD plane each time, and on the RK3568 that much memory traffic made the screen
flicker black.

With `--front-buffer` the video plane scans out one fixed buffer and each decoded frame is copied
into it by RGA as soon as it leaves the decoder - no wait for vblank, at the cost of tearing. The
"scan-out" point is then the end of that copy, so `display_ms` is the copy time (~4.5 ms for 1080p
on the RK3568); on a 60 Hz output this took capture -> display from 66 to 51 ms median.

With `--vsync-lock` the display thread flips once per refresh, a lead before the vblank, and trims
the refresh rate (+-1000 ppm: the kernel's debugfs `vsync_adjust` on Rockchip's VOP2, the pixel
clock through sysfs `pclk_hz` on the Artosyn VO) so that every frame goes out
after the same capture -> scan-out latency (see `src/vsync_lock.h`). It publishes, twice a second:

| Fact                         | Type   | Description                                                                |
|:-----------------------------|:-------|:---------------------------------------------------------------------------|
| `video.sync.state`           | string | `locked`, `locking`, `free` (video rate not lockable), `idle` (no video)   |
| `video.sync.locked`          | bool   | the phase holds                                                            |
| `video.sync.ppm`             | int    | the refresh rate trim                                                      |
| `video.sync.error_ms`        | double | phase error                                                                |
| `video.sync.wait_ms`         | double | the median frame's wait from decoded to its vblank                         |
| `video.sync.margin_ms`       | double | how far the late frames (99th percentile) lag the median                   |
| `video.sync.lead_ms`         | double | commit lead before the vblank                                              |
| `video.sync.drops_per_s`     | double | frames never shown (late for their vblank), over the last 10 s             |
| `video.sync.misses_per_s`    | double | commits that missed their vblank, over the last 10 s                       |

With `--frame-shm <name>` the live video comes from a frame-shm ring that ar8030-transport-rx
fills (`rx -R <name>`, ar8030-transport `docs/ground-frame-ring.md`) instead of RTP on the UDP
port: whole access units (or, in slice mode, one NAL per feed) go straight from the ring to the
decoder, with no GStreamer element in the live path; an empty pipeline remains for the DVR
recorders (the raw one gets the access units through an appsrc). Keyframe requests go to rx's relay
on 127.0.0.1, a `DISCONT` entry (frames missing in front of it) asks for one, and nothing reaches the
decoder before an access unit with an SPS. Recorders start and stop in a thread of their own, never
the one reading the ring (it holds only ~4 frames). With `--audio --frame-shm-audio <name>` the air
unit's RTP/Opus audio comes from rx's audio ring (`rx -A <name>`) into the same playback branch and
DVR audio tap as on the RTP path. Not in this mode: the network restream.

There are many facts based on Mavlink telemetry, see `mavlink.c`. All of them have tags "sysid" and
"compid", but some have extra tags.
Currently implemented fact categories are grouped by Mavlink message types:

| Fact                                | Type     | Description                                                                                                                                                                                                                       |
|:------------------------------------|:---------|:----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `mavlink.heartbeet.base_mode.armed` | bool     | Is drone armed?                                                                                                                                                                                                                   |
| `mavlink.raw_imu.*`                 | int      | Raw values from gyroscope and accelerometer, See [RAW_IMU](https://mavlink.io/en/messages/common.html#RAW_IMU)                                                                                                                    |
| `mavlink.sys_status.*`              | int/uint | Some of the fields from [SYS_STATUS](https://mavlink.io/en/messages/common.html#SYS_STATUS)                                                                                                                                       |
| `mavlink.battery_status.*`          | int      | Some of the fields from [BATTERY_STATUS](https://mavlink.io/en/messages/common.html#BATTERY_STATUS)                                                                                                                               |
| `mavlink.rc_channels_raw.chanN`     | uint     | Raw values of remote control chanels (N is from 1 to 8)                                                                                                                                                                           |
| `mavlink.gps_raw.*`                 | int/uint | Raw data from GNSS sensor, see [GPS_RAW_INT](https://mavlink.io/en/messages/common.html#GPS_RAW_INT)                                                                                                                              |
| `mavlink.vfr_hud.*`                 | double   | Metrics common for fixed wing OSDs, see [VFR_HUD](https://mavlink.io/en/messages/common.html#VFR_HUD)                                                                                                                             |
| `mavlink.global_position_int.*`     | int      | Position estimation based on sensor fusion, see [GLOBAL_POSITION_INT](https://mavlink.io/en/messages/common.html#GLOBAL_POSITION_INT)                                                                                             |
| `mavlink.attitude.*`                | double   | See [ATTITUDE](https://mavlink.io/en/messages/common.html#ATTITUDE)                                                                                                                                                               |
| `mavlink.radio_status.*`            | uint/int | Status of various radio equipment. Tags `{sysid: 3, compid: 68}` encode the [injected status of WFB-ng receiver](https://github.com/svpcom/wfb-ng/blob/4ea700606c259960ea169bad1f55fde77850013d/wfb_ng/conf/master.cfg#L227-L228) |
| `mavlink.calculated.radio_status.snr` | int    | SNR that doesn't come from Mavlink packet, but is calculated as `radio_status.rssi - radio_status.noise` |

More can be easily added later. You can use `DebugWidget` to inspect the current raw value of the fact(s).

Pixelpilot is also able to connect to WFB-ng statistics API and extract some of the facts from there.
Receiving packets statistics (each fact has "id" tag - channel name, eg "video"/"mavlink"/"tunnel" etc),
the last section of the name is either `delta` or `total`:

| Fact                                | Type | Description                                  |
|:------------------------------------|:-----|:---------------------------------------------|
| `wfbcli.rx.packets.all.delta/total` | uint | Number of packets received                   |
| `wfbcli.rx.packets.all_bytes.*`     | uint | Number of bytes received                     |
| `wfbcli.rx.packets.dec_err.*`       | uint | Number of packets we failed to decrypt       |
| `wfbcli.rx.packets.session.*`       | uint | Number of session packets received           |
| `wfbcli.rx.packets.data.*`          | uint | Number of payload packets received           |
| `wfbcli.rx.packets.uniq.*`          | uint | Number of unique packets received            |
| `wfbcli.rx.packets.fec_rec.*`       | uint | Number of packets recovered with FEC         |
| `wfbcli.rx.packets.lost.*`          | uint | Number of packets we failed recover with FEC |
| `wfbcli.rx.packets.bad.*`           | uint | Number of packets lost due to internal errors|
| `wfbcli.rx.packets.out.*`           | uint | Number of good packets                       |
| `wfbcli.rx.packets.out_bytes.*`     | uint | Number of good bytes                         |

Receiving per-antenna statistics (each fact has "id" - channel name and "ant_id" - antenna number tags)
| Fact                           | Type   | Description                                     |
|:-------------------------------|:-------|:------------------------------------------------|
| `wfbcli.rx.ant_stats.freq`     | uint   | Antenna frequency, MHz, eg 5800                 |
| `wfbcli.rx.ant_stats.mcs`      | uint   | MCS value for this antenna                      |
| `wfbcli.rx.ant_stats.bw`       | uint   | Bandwidth value for antenna (MHz)               |
| `wfbcli.rx.ant_stats.pkt_recv` | uint   | Number of WiFi packets received by this antenna |
| `wfbcli.rx.ant_stats.rssi_avg` | int    | Average RSSI for this antenna                   |
| `wfbcli.rx.ant_stats.snr_avg`  | double | Average SNR for this antenna                    |

Transmitting packets stats (same tags as receiving packets), add `delta` or `total` in the end:

| Fact                                     | Type | Description                              |
|:-----------------------------------------|:-----|:-----------------------------------------|
| `wfbcli.tx.packets.injected.delta/total` | uint | Number of successfully injected packets  |
| `wfbcli.tx.packets.injected_bytes.*`     | uint | Number of successfully injected bytes    |
| `wfbcli.tx.packets.dropped.*`            | uint | Number of dropped packets                |
| `wfbcli.tx.packets.truncated.*`          | uint | Number of truncated (?) packets          |
| `wfbcli.tx.packets.fec_timeouts.*`       | uint | ?                                        |
| `wfbcli.tx.packets.incoming.*`           | uint | Even TX interface may receive, n packets |
| `wfbcli.tx.packets.incoming_bytes.*`     | uint | Even TX interface may receive, n bytes   |

RF chip temperature, tagged with `ant_id`:

| Fact                     | Type | Description                        |
|:-------------------------|:-----|:-----------------------------------|
| `wfbcli.rf_temperature`  | uint | Temperature of RX chip per-antenna |


Pixelpilot can collect some of the ground station OS metrics: CPU load, CPU and GPU temperature,
(external) power supply voltage and current meter. They should be explicitly enabled
in `--config pixelpilot.yaml` configuration file as `os_sensors` section.
When enabled, following facts become available:

| Fact                     | Type   | Description                                                     |
|:-------------------------|:-------|:----------------------------------------------------------------|
| `os_mon.cpu.load_total`  | uint   | CPU load percentage                                             |
| `os_mon.cpu.load_iowait` | uint   | Percentage of CPU IO-WAIT (if too high - maybe SD card is bad?) |
| `os_mon.temperature`     | double | Chipset temperature, millidegrees C                             |
| `os_mon.power.voltage`   | double | Power supply voltage, mV                                        |
| `os_mon.power.current`   | double | Current measurement, mA                                         |
| `os_mon.power.power`     | double | Power (roughly `voltage * current`), uW (microwatt)             |
| `os_mon.fan.duty`        | uint   | PWM fan duty cycle, % (0 while the PWM channel is disabled)     |

* temperature facts are tagged with `name` and `sensor` of the sensor/chipset
* power facts are tagged with `sensor` - ID of the sensor (`hwmonN`, see `/sys/class/hwmon/`,
  or the `name` of an `iio` sensor, see below)

See [os_monitor_demo_osd.json](os_monitor_demo_osd.json) for examples.

NOTE: power sensor (ina226) should be installed and configured separately!

##### Supply voltage from an ADC (`iio` power sensor)

Boards without an INA226 often measure their input voltage on one of the SoC's own ADC channels
behind a resistor divider. Such a channel can be added as a `power` sensor of type `iio`:

```yaml
os_sensors:
  power:
    - type: iio
      path: /sys/bus/iio/devices/iio:device0/in_voltage5_raw
      multiplier: 16     # resistor divider ratio (default 1)
      offset_mv: -300    # added after scaling, e.g. a diode drop (default 0)
      name: vrx          # `sensor` tag of the fact (default: the file name, `in_voltage5_raw`)
```

Once a second it reads `path` and the `in_voltage_scale` file next to it (mV per LSB, Linux IIO
ABI), averages the last 10 samples and publishes

```
os_mon.power.voltage = raw * in_voltage_scale * multiplier + offset_mv    (mV, clamped at 0)
```

tagged `sensor=<name>`. Only `os_mon.power.voltage` is published — a divider can't measure current
or power. A missing `path` or `in_voltage_scale` disables the sensor with an error in the log.

Caddx VRX Pro: stock firmware reads the goggles' supply on SARADC channel 5 and shows
`mV * 16 - 300` as "G-Volt" — exactly the example above (≈ 9.01 V on a 9 V bench supply). Channel 6
on the same ADC is the button ladder (`adc_input.cpp`). To show it, e.g.:

```json
{
    "name": "Goggle supply voltage",
    "type": "IconTplTextWidget",
    "x": -250,
    "y": 125,
    "icon_path": "head_mounted_device.png",
    "template": "%.2fV",
    "facts": [
        {"name": "os_mon.power.voltage", "tags": {"sensor": "vrx"}, "convert": "x / 1000"}
    ]
}
```

Filter by the `sensor` tag whenever more than one power sensor may publish.

##### Fan speed from a PWM channel (`fan` sensor)

A fan driven by a sysfs PWM channel can publish its duty cycle:

```yaml
os_sensors:
  fan:
    - type: pwm              # the only type so far
      device: fe6e0000.pwm   # platform device of the pwmchip (robust against pwmchipN renumbering)
      channel: 0             # pwmN under that chip (default 0)
      name: vrx              # `sensor` tag of the fact (default: the device name)
```

Once a second it reads `period`, `duty_cycle` and `enable` of that channel and publishes
`os_mon.fan.duty` (percent, 0 while disabled) tagged `sensor=<name>`. Nothing is published until
the channel is exported — this only reads it; whatever drives the fan (on the Caddx VRX Pro the
board's `gs-fan` loop, set from the menu under System → Fan) owns it.

The VRX Pro's own layout shows it with the Material `mode_fan` icon on one row with the SoC and
GPU temperature (`temperature` sensors `thermal_zone0`/`thermal_zone1`, filtered by their `name`
tag `soc-thermal`/`gpu-thermal`, as `%.0f°C/%.0f°C` in a second widget at `x: -250`):

```json
{
    "name": "Fan speed",
    "type": "IconTplTextWidget",
    "x": -100,
    "y": 185,
    "icon_path": "mode_fan.png",
    "template": "%d%%",
    "hide_when_undefined": true,
    "facts": [
        {"name": "os_mon.fan.duty", "tags": {"sensor": "vrx"}}
    ]
}
```

#### Widgets

Currently we have generic widgets and more ad-hoc specific ones. Generic widgets normally can be used
to display any fact (as long as datatype matches):

* `{"type": "TextWidget", "text": "..."}` - displays a static string of text
* `{"type": "TplTextWidget", "template": "..."}` - displays a string of text by replacing placeholders with
  the fact values. Supported placeholders are `%i` or `%d` - integer, `%b` - boolean, `%u` - unsigned,
  `%s` - string, `%f` / `%.0f` / `%.4f` - float with optional precision specifier
* `{"type": "IconTplTextWidget", "template": "...", "icon_path": "foobar.png"}` - displays a
  graphical icon followed by templatized text string
* both template widgets accept `"hide_when_undefined": true` - the widget is hidden while none of
  its facts has a value (never published, or flushed) instead of showing `?`; useful for facts that
  only exist in some setups or RX modes
* `{"type": "BoxWidget", "width": 100, "height": 100, "color": {"r": 255, "g": 255, "b": 255, "alpha": 128}}` - displays
  a static square. Might be good as a background. With facts and `"hide_when_undefined": true` it is
  hidden while none of them has a value, like the template widgets on it.
* `{"type": "BarChartWidget", "width": 100, "height": 100, "window_s": 5, "num_buckets": 10, "stats_kind": "sum/min/max/count/avg"}` - displays
 a simple bar chart for the single fact's statistics. Each bar represents
 either minimum or maximum or sum or count or average of the fact over time interval. Can be used to show
 eg the average video bitrate or RSSI or FPS.
* `{"type": "PopupWidget", "timeout_ms": 2000}` - displays a stacked pop-ups with text facts which fade-away after timeout.
* `{"type": "DebugWidget"}` - displays debug information (name, type, tags, value) about fact(s)
* `{"type": "IconSelectorWidget"}` - display a icon based on a fact's value

Text is rendered with LVGL's built-in Montserrat font, which only covers ASCII plus the degree sign
`°` (U+00B0) and a few symbols. Any other character comes out as an empty box - watch out for
look-alikes such as `⁰` (U+2070, superscript zero).

Specific widgets expect quite concrete facts as input:

* `DvrStatusWidget` - shows up when DVR is recording and is hidden when not.
  Uses `dvr.recording` fact
* `VideoWidget` - shows FPS and video resolution.
  Uses `video.displayed_frame`, `video.width`, `video.height` facts
* `VideoBitrateWidget` - shows video bitrate (not radio link, but video!).
  Uses `gstreamer.received_bytes` fact
* `VideoDecodeLatencyWidget` - shows video frame decode and display latency (avg/min/max).
  Uses `video.decode_and_handover_ms` fact
* `GPSWidget` - displays GPS fix type (no fix / 2D fix / 3D fix etc) and GPS coordinates.
  Uses `mavlink.gps_raw.fix_type`, `mavlink.gps_raw.lat` and `mavlink.gps_raw.lon` facts
* `{"type": "BatteryCellWidget", "template": "%.2fV", "critical_voltage": 3.5, "max_voltage": 4.2, "num_cells": "even"}` -
  displays the individual cell voltage; the number of cells can be provided explicitly or auto-detected
  from `max_voltage` and current pack voltage. Text changes color to yellow (20%) transitioning to
  red (0%) when voltage approaches the `critical_voltage`. Change `critical_voltage` to ~3 for LiIon
  and 3.5 for LiPo. This widget takes millivolts and is designed to work with `os_mon.power.voltage`,
  but can probably be used with Mavlink as well.
* `{"type": "IconSelectorWidget", "ranges_and_icons": [{"range": [0, 10], "icon_path": "0_10.png"}, {"range": [11, 20], ...}]}` - shows
  different icon depending on the range where the value lands to.
* `{"type": "SignalWarningWidget", "threshold": -80, "critical": -95}` - draws a red warning border
  around the video that fades in as the signal drops below `threshold`, reaching full intensity at
  `critical`. Omit `critical` for a simple on/off (full border the moment the value crosses `threshold`).
  Accepts **one or more** numeric facts and reacts to the **best (highest)** value among them, so you
  can bind every antenna's RSSI (`wfbcli.rx.ant_stats.rssi_avg` with different `ant_id` tags) and the
  border only appears once even the strongest antenna has dropped below `threshold`. Lower values are
  treated as worse, so it suits RSSI in dBm. The widget's `x`/`y` are ignored (it always covers the
  whole screen).
* `{"type": "MspDisplayPortWidget", "font_path": "font.png", "udp_port": 14551}` - renders an MSP
  DisplayPort OSD coming from a flight controller (Betaflight / INAV / ArduPilot). It listens for
  DisplayPort messages over UDP (`udp_port`, default 14551) and draws the character grid using the
  bitmap font glyph atlas at `font_path` (required), scaling the grid to fill the screen. Takes no facts.

## Color Correction

PixelPilot supports a real-time GPU-accelerated color transform applied to the live video feed.
The transform formula is:

```
output = clamp((input + offset) * gain, 0, 1)
```

Default values are `offset = -0.15` and `gain = 2.5`, which produce a high-contrast FPV look.
The transform is applied via an EGL/GLES2 shader directly on the DRM buffer (NV12), so there is no CPU copy overhead.

When color correction is active, the OSD overlay is also GPU-processed with the **inverse** transform so that OSD elements remain visually correct.

If DVR re-encoding is enabled alongside color correction, the recorded video uses the same color-corrected frames.

Parameters can be adjusted live through the GSMenu.

## GSMenu

The gsmenu provides a ui to modify air and ground settings.
Navigation is controlled via a GPIO buttons.
GPIO mapping can be configured in pixelpilot.yaml, see example.
PixelPilot_rk will take ownership of the needed gpios.
Settings on air and ground are get/set useing the gsmenu.sh script.

Install gsmenu.sh dependencies:
```
git clone https://github.com/OpenIPC/yaml-cli.git
cd yaml-cli
cmake -B build
sudo cmake --build build --target install
curl -L -o /usr/local/bin/yq https://github.com/mikefarah/yq/releases/download/v4.45.4/yq_linux_arm64
chmod +x /usr/local/bin/yq
sudo apt install drm-info jq netcat
```

### Navigation
Navigation mode:
  - Up/Down: Navigate
  - Right: Select page / Start edit mode
  - Left: Back/Close

Edit mode:
  - Up/down: Change value
  - Right: Confirm selection
  - Left: Back/Cancel

Keyboard mode:

  - Up/Down/Left/Right: Select key
  - Enter: Press selected key

When not in menu Up/Down will open the menu.

### OSD editor

System Settings → OSD edits the OSD layout (the `--osd-config` file) while the OSD is running;
every change shows at once.

* The list shows the widgets, bottom layer first; the selected widget is outlined on the screen
  (widgets that are normally hidden, like the DVR indicator, show a preview).
* Add widget: pick a type, then place it with the arrow keys.
* A widget's page has its settings (text, icon, sizes, colors, ...), its facts, draw order,
  Duplicate and Delete.
* Facts are picked from lists: category → fact → source (e.g. which antenna), with the current
  value next to each. Text widgets get a placeholder for each fact added (`%d`, `%u`, `%.2f`,
  `%s`, `%b`, matching the fact's type); edit the text around it as you like.
* Position: the menu hides and the arrow keys move the widget (holding a key speeds up).
  Center (Enter) keeps the position, holding center (or x / Esc) cancels. x/y count from an edge
  or the center of the screen (see [OSD config](#osd-config)), which keeps a widget in its place
  on other screen sizes; Horizontal/Vertical (from left / center / right, from top / center /
  bottom) switch that without moving the widget.
* Save writes the file (the original is kept once as `<file>.bak`); Revert to saved discards the
  changes. Leaving the editor with unsaved changes asks first.

With "Record OSD in DVR" on, the editor's outline and menus are recorded too.

## Known issues

1. Video is cropped when the fpv feed resolution is bigger than the screen mode.
1. Crashes when video feed resolution is higher than the screen resolution.

## The way it works

It uses `gstreamer` to read the RTP media stream from video UDP.
It uses `mpp` library to decode MPEG frames using Rockchip hardware decoder.
It uses [Direct Rendering Manager (DRM)](https://en.wikipedia.org/wiki/Direct_Rendering_Manager) to
display video on the screen, see `drm.c`.
It uses `mavlink` decoder to read Mavlink telemetry from telemetry UDP (if enabled), see `mavlink.c`
It uses `lvgl` to draw OSD elements (if enabled), see `osd.cpp`, and to draw the gsmenu.
It writes non-decoded MPEG stream to file as DVR (if enabled) using `minimp4.h` library.
It uses EGL/GLES2 (via `frame_colorcorrect.cpp`) to apply a GPU color transform to decoded frames before display and recording.
It uses Rockchip MPP hardware encoder (`mpp_encoder.cpp`) to optionally re-encode the color-corrected video with OSD blended in for DVR recording.
The `EncoderPacer` (`encoder_pacer.cpp`) decouples the decoder from the re-encoder, ensuring the encoder receives frames at a steady target FPS.

Pixelpilot starts several threads:

* main thread:
  controls gstreamer which reads RTP, extracts MPEG frames and
  - feeds them to MPP hardware decoder
  - sends them to DVR thread via mutex-protected `std::queue` (if enabled)
* DVR_THREAD (if enabled):
  reads video frames and start/stop/shutdown commands from main thread via `std::queue` and writes
  frames them to disk using `minimp4` library.
  It yields on a condition variable for DVR queue
* FRAME_THREAD:
  reads decoded video frames from MPP hardware decoder and forwards them to `DISPLAY_THREAD`
  through DRM `output_list` protected by `video_mutex`.
  Seems that thread vields on `mpi->decode_get_frame()` call waiting for HW decoder to return a new frame
* DISPLAY_THREAD:
  reads decoded frames and OSD from `video_mutex`-protected `output_list` and calls `drm*` functions to
  render them on the screen.
  The loop yields on `video_mutex` and `video_cond` waiting for a new frame to
  display from FRAME_THREAD
* MAVLINK_THREAD (if OSD and mavlink configured):
  reads mavlink packets from UDP, decodes and updates `osd_vars` (without any mutex).
  The loop yields on UDP read.
* WFBCLI_THREAD (if OSD is enabled):
  connects to the local WFB instance stats API, reads JSON stats messages and publishes OSD facts.
  The loop yields on TCP read.
* OSD_THREAD (if OSD is enabled):
  takes `drm_fd`, `output_list` and JSON config as thread parameters,
  receives Facts through mutex-with-timeout-protected `std::queue`, feeds Facts to widgets and
  periodically draws widgets on a buffer inside `output_list` using LVGL.
  The loop yields on queue's mutex with timeout (timeout in order to re-draw OSD at fixed intervals).
* ENCODER_PACER_THREAD (if DVR re-encoding is enabled):
  wakes at the target FPS interval and submits the most recent decoded frame to the MPP re-encoder.
  Drops frames when the source is faster than the target FPS; repeats the last frame when slower.
* MPP_ENCODER_THREAD (if DVR re-encoding is enabled):
  receives frames via an RPC queue from the pacer and encodes them with the Rockchip MPP hardware
  encoder. Handles live bitrate, FPS, and codec changes without full re-initialisation where possible.

## Release

* update project version in `CMakeList.txt`: `project(pixelpilot, VERSION <X.Y.Z>)`, in
  `Makefile`: `DEB_VERSION`, and update `debian/changelog` (with `dch -v <X.Y.Z>`). Commit
* push that commit to master (either directly or with PR)
* tag the tip of the master branch with the same `<X.Y.Z>` version
* run `git push --tags`; it will trigger a build job that would publish a new GitHub release
