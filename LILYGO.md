# LILYGO T-Embed CC1101 and CC1101 Plus

The public release is **v4.3.1**. See the [release notes](docs/releases/v4.3.1.md) and [first-install guide](docs/first-install.md) when coming from another firmware. A physical LCD GitHub installation completed during engineering qualification; [remaining checks](docs/lcd-completion-qualification.md) are tracked separately.

For backup, firmware-only A/B installation, verification and recovery, follow [the standard flashing procedure](docs/flashing.md). Use the shared `lilygo-t-embed-cc1101` firmware for either CC1101 or CC1101 Plus; it includes display, interactive UI, local commands and the matching web UI.

The maintained baseline is cjkas v4.0.2, pinned at
`07bffdec6b540cc99f31d02d7e6de6d3d1e7f8f3`; see the
[baseline decision](docs/adr/0008-lilygo-maintained-baseline.md). Current main adds
the full LCD workflows and verified updater. Start with the [LCD guide](docs/lilygo-local-ui.md)
and [capability audit](docs/lcd-capability-audit.md). Dated bring-up/installation
records describe historical builds, not the version running on a board now.

## Build without connecting a device

Requires Linux, Git, `uv`, and network access for pinned tool downloads. From the repository root, use Bash:

```bash
bash tools/setup-lilygo.sh
bash tools/build-lilygo.sh
```

The setup/build scripts never open a serial port or flash a board. Python build tools live in `${ESPSOMFY_TOOL_CACHE:-$HOME/.cache/espsomfy-lilygo}`; pioarduino keeps its downloaded platform/compiler packages in `~/.platformio`. Firmware and bundled web versions come from the checkout’s `data-src/appversion`; package metadata also binds the source revision and actual compiler configuration. Compare these with Details and the running image identity when verifying an installation. The pinned pioarduino Core 6.2.1 uses platform 55.03.312 (Arduino 3.3.12), with the exact library versions in `platformio.ini`. The vendored CC1101 driver comes from the pinned baseline. This replaces the old Arduino CLI build; historical tool versions and generated v2.4.7 binaries are not inputs to this build.

The shared release environment `lilygo-t-embed-cc1101` selects `ESPSOMFY_LILYGO_T_EMBED_CC1101`, ESP32-S3 N16R8, QIO flash at 80 MHz, 16 MB physical flash, 8 MB OPI PSRAM and hardware USB CDC. The ROM image header uses DIO while the SDK enables configured QIO after boot; the manifest distinguishes these. Generic environments keep upstream settings. Artifacts and a validated board-specific manifest are produced locally under `build/lilygo-t-embed-cc1101/` by default; see the build script for exact output names. Hashes identify the artifacts and source inputs, but are not signatures or authorization to install them.

## Partitions and migration limits

See the [standard-layout experiment](docs/lilygo-standard-layout.md) for the comparison with xkain, alternatives and offline build evidence.

| Partition | Offset | Size |
|---|---|---|
| NVS | `0x9000` | `0x5000` |
| OTA selection | `0xe000` | `0x2000` |
| App 0 | `0x10000` | `0x330000` |
| App 1 | `0x340000` | `0x330000` |
| LittleFS | `0x670000` | `0x180000` |
| Core dump | `0x7f0000` | `0x10000` |

The build selects the pinned Arduino SDK’s standard `default_8MB.csv`, matching cjkas’s generic S3 release layout. Each OTA app slot is 3.1875 MiB and LittleFS is 1.5 MiB. Physical flash from `0x800000` through `0xffffff` remains unallocated. The manifest checks the actual binary partition table and image sizes against this table. Firmware-only artifacts target an inactive application slot on an already provisioned matching layout. The canonical package includes bootloader/partition evidence but no filesystem image. LittleFS remains allocated for private configuration and counters; the public web UI is immutable inside the application. The November 6 installation used a separately reviewed, state-preserving three-segment plan; it is not permission to install pristine filesystem artifacts or reuse stale counters.

The historical v2.4.7 table used `0x140000` app slots and LittleFS at `0x290000`. The standard app slots overlap that old LittleFS location. They also differ from the earlier offline Plus candidate’s custom table (`app1` at `0x310000`, LittleFS at `0x610000`); those packages are not interchangeable. Preserving NVS offsets alone does not preserve authoritative `shades.cfg`, nor make a provisioning write safe. A merged image can also overwrite NVS with padding. Export plus raw backup, verified independent extraction, latest counters, and an exact reviewed write/restore plan are required before an approved migration. Do not use old guide flash commands with these artifacts; follow [the current flashing procedure](docs/flashing.md).

## Board wiring and radio behavior

| Function | GPIO / setting |
|---|---|
| Peripheral power | 15 HIGH |
| CC1101 SCK / MOSI / MISO | 11 / 9 / 10 |
| CC1101 CS / GDO0 TX / GDO2 RX | 12 / 3 / 38 |
| RF SW1 / SW0 | 47 HIGH / 48 HIGH for 433 MHz path |
| Display CS / SD CS / nRF24 CS | 41 HIGH / 13 HIGH / 44 HIGH |
| nRF24 CE / display backlight | 43 LOW / 21 LOW |

Deselect shared-SPI peripherals before enabling power, select the 433 MHz filter and allow the rail to settle. Before CC1101 initialization, release SPI ownership, perform the bounded MISO-ready check and initialize SPI on the mapped pins. Retain the vendored driver’s Arduino 3 SPI handling, and cjkas’s radio lock and scheduling. Invalid frequency or failed initialization leaves the integrated radio unavailable to software: RX interrupts stay detached and new TX work is refused. A failed reconfiguration can leave the physical chip in its previous RX state; this does not prove hardware idle. The synthesizer default is 433.42 MHz; the selected filter accepts 387–464 MHz.

Radio pin settings are fixed against saved, imported and UI values. Board control pins, USB 19/20 and flash/OPI PSRAM 26–37 are reserved against relay assignments even when the radio is disabled. The shared build starts the display and local interface. SD and nRF24 drivers are not started. UART0 shares pins with nRF24, so diagnostics use USB CDC.

## State and Home Assistant compatibility

Synthetic format24 tests exercise the native record parser for shade/group identities, calibration, protocol and group membership without opening private backups. A restore on the same controller keeps the higher per-address NVS/file rolling code. That avoids lowering counters when importing a stale export. An empty replacement NVS can only recover primary counters present in the export. Linked-remote counters are absent from format24 and remain NVS-only. Older raw snapshots are not automatically safe after more commands have been sent. The inherited 16-bit next-code wrap at 65535 is unchanged; this port does not invent new codes or motor resynchronization.

The baseline HA integration is [cjkas/ESPSomfy-RTS-HA v3.0.4](https://github.com/cjkas/ESPSomfy-RTS-HA/tree/0d3bc1349ac1047c843e87ea21381b069d786fb2), revision `0d3bc1349ac1047c843e87ea21381b069d786fb2`. Features that add protocol operations need the matching firmware and HA integration changes; use the current [protocol guide](docs/PROTOCOL.md) and advertised schema. Firmware 4.x uses protocol 2 on `ws://host/ws` port 80, with login according to the configured security mode. Old ports 8080/8081 and HTTP model APIs are removed. A stock v2.4.7 integration is incompatible. HA deployment is separate from firmware installation. HA’s update display does not implement device-side GitHub pull installation. The LCD changes from this fork’s firmware 4.0.1 through 4.6 preserve existing cover control/state protocol contracts and do not require an HA update for those operations. The validated integration baseline remains v3.0.4; this is not a claim about the current live installation or the earliest compatible release. Its firmware-notification feed still checks cjkas releases, so notifications for this fork require a separate integration change; protocol-2 firmware installation from HA remains disabled.

## Offline checks and deployment prerequisites

Run native tests with pioarduino and a host C++ compiler; no board is needed:

```bash
~/.cache/espsomfy-lilygo/pio-python/bin/pio test -e native
node --test 'test/js/*.test.js'
bash test/scripts/test_set_version.sh
CXX=g++ bash tools/check-lilygo-build-rules.sh
```

`pio test -e native` covers the board pins, GPIO startup order and radio readiness (`test_boardprofile`, `test_boardprofile_plus`, `test_radioreadiness`). The last command compiles `src/LilygoBuild.h` with each missing, wrong-target or conflicting LILYGO feature set and fails if one is accepted. Use the cache override consistently if configured. Build-tool tests and exact artifact verification are recorded in [the port validation report](docs/lilygo-port-validation.md).

Compile, GPIO harness and fake-device protocol results do not prove RF transmission, actual calibration accuracy, real-device import or rollback. Before considering deployment, finish [recovery validation #9](https://github.com/SidShaytay/ESPSomfy-RTS/issues/9), [safe releases/pull updates #12](https://github.com/SidShaytay/ESPSomfy-RTS/issues/12), and the relevant [security review #14](https://github.com/SidShaytay/ESPSomfy-RTS/issues/14). Obtain explicit approval for a concrete migration plan. Do not flash the sole working board, transmit with duplicate identities, pair, calibrate or issue motor commands as a substitute for offline evidence.

## One firmware for CC1101 and Plus

Use `lilygo-t-embed-cc1101` on both standard CC1101 and CC1101 Plus. The Plus adds nRF24, which this project leaves unused; their reviewed radio/display/input/power/memory wiring permits one shared firmware. It requires `ESPSOMFY_STATUS_DISPLAY`, `ESPSOMFY_LOCAL_UI` and `ESPSOMFY_LOCAL_COMMANDS` and `ESPSOMFY_BUNDLED_WEB`, with pinned GFX 1.12.1 and BusIO 1.17.4. Generic targets do not inherit these features.

There is one environment, image and package identity. Package `compatible_boards` names exactly standard CC1101 and Plus under the same reviewed flash/PSRAM/layout/feature requirements; unknown and generic S3 hardware cannot match. The Plus-only environment/macro and all `-display`, `-ui` and `-ui-preview` release names are rejected; they are not aliases.

This build consolidation preserves the existing LCD controls; complete web/LCD coverage remains tracked in the [capability matrix](docs/lcd-web-capability-matrix.md). See the [local UI guide](docs/lilygo-local-ui.md), [status fallback](docs/lilygo-status-display.md), and [pinned manufacturer/revision audit](docs/lcd-build-audit.md). A shared image does not replace physical qualification of each actual board/revision.

For existing installations, identify actual hardware, running features and layout using the separately authorized procedure in [flashing](docs/flashing.md). Historical Plus/suffix profile IDs need an explicit transition; compatibility is not inferred from the new image name. The shared updater now checks the exact supported-hardware, source, layout,
asset mode, image and digest binding. It refuses incompatible releases; it does
not infer compatibility from a filename or offer a generic-image fallback.

## Firmware includes the web UI

On the shared LILYGO build, `firmware.bin` contains the exact generated gzip web assets. Firmware and web UI change or roll back together in the same OTA application slot; no separate `littlefs.bin` is built or packaged. The partition table and private LittleFS/NVS data remain unchanged. Generic boards retain filesystem-based web assets through the [prepared browser update workflow](docs/generic-filesystem-update.md).

The bundled browser hides the separate web-image control and explains that firmware includes the web UI. The server also refuses `/updateApplication` with HTTP 410 before allocating an update session or touching storage. Backup, restore and manual firmware controls remain available under their existing authorization rules. Accepting a filename in the picker is only a convenience: it does not validate the image's hardware, layout, profile or digest.

The build uses the checkout’s actual `data-src/appversion` value, and `/appversion` reads that compiled source value. A stale filesystem web version cannot override it. The firmware version adds the commit, such as `v4.3.1+25311cf`, unless the build is the tagged release. The package verifies every embedded asset, source version and compatibility digest against the actual compiler metadata. Its artifact manifest is schema 2; the shared updater profile/release identity is schema 3 with `assets_mode="bundled"` and feature mask 15. These packaging schemas do not change web protocol 2.

Run `bash tools/test-update-assets.sh` for generated bundle, HTTP, hash/cancellation and version-source tests, and `bash tools/test-application-upload.sh` for early bundled refusal and retained generic behavior. The [verified installer and continuous boot-health/idle rollback](docs/lcd-github-updates.md) are implemented. Offline tests and builds do not establish installed state or physical update/rollback behaviour.
