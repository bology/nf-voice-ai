<!-- SPDX-License-Identifier: MPL-2.0 -->
<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-dark.svg">
    <img src="docs/assets/logo-light.svg" alt="NBTFoundry" height="44">
  </picture>
</p>

<h1 align="center">Voice AI for NBT Manager</h1>

> **Warning: installing or modifying this software can brick your head unit. Recovery may require professional service or replacement, at your expense. Provided AS IS; use at your own risk, subject to applicable law.** [Read the risk and liability disclaimer](DISCLAIMER.md).

An application for the iDrive screen on the [NBT App SDK](https://github.com/NBTFoundry/sdk),
installed and launched through [NBT Manager](https://github.com/NBTFoundry/manager).

**Supported head units:** BMW NBT Evo (iDrive 6).

Not affiliated with or endorsed by BMW AG. BMW, iDrive and NBT are trademarks
of BMW AG.

## What it does

Both milestones start with a long press (about 0.75 s) of the steering-wheel
voice button. Short presses stay with iDrive's own voice control. Neither
milestone uses speech recognition, a network connection, an account or an API
key: all speech is pre-generated PCM played through `nbt::app::MixPrompts`.
On a desktop without a mixer the answer is on the screen and in the log only.

### `status` (default) — a read-only car status report

This is the ID6 analogue of an ID7/MGU assistant's `query_vehicle_status`.
A fixed, **signed** allow-list of six iDrive `car-data` properties is read;
each value is parsed strictly for a number, and that number is spoken digit by
digit from pre-generated Chinese clips and shown on the screen.

| Spoken | `car-data` property | JSON field | Unit |
| --- | --- | --- | --- |
| total odometer | `driving.odometer` | `odometer` | km |
| remaining range | `sensors.fuel` | `fuel.range` | km |
| outside temperature | `sensors.temperatureExterior` | `temperatureExterior` | °C |
| cabin temperature | `sensors.temperatureInterior` | `temperatureInterior` | °C |
| climate setpoint | `climate.driverSettings` | `driverSettings.desiredTemperature` | °C |
| current speed | `driving.speedActual` | `speedActual` | km/h |

**Grounded by construction.** Only a number the car actually published is
spoken. A missing property file, a missing JSON field or a non-numeric value
is reported as "no data" — never guessed, never filled in from another field.
If the `car-data` capability was not granted at install time, the app says so
instead of inventing values. `nbt::app::CarData` has a read API only, and the
signed package declares no MOST tx, no diagnostics control and no SOME/IP
write, so the app **cannot** change climate, lights or seats.

### `answer` — the offline phrase demo

Long-press, speak, release: the car microphone is recorded and one of four
short spoken Chinese phrases is chosen from how much was said (silence asks
you to repeat). It is an offline, end-to-end check of button, microphone,
mixer and screen. **There is no speech recognition**: understanding what was
said and talking to a real assistant is the next milestone.

### Modes

`Mode` in the app's settings:

| Mode | Behaviour |
| --- | --- |
| `status` (default) | the read-only spoken car status report above |
| `answer` | the offline phrase demo above |
| `loopback` | the car microphone plays straight to the speakers |
| `probe` | only logs MOST button messages |

### How this relates to ID7 / MGU

ID7/MGU assistants (the community `bmw-voice`, `M-Copilot`, and BMW's own
generative-AI assistant) run as rooted OAP JavaScript apps with an internet
uplink, an LLM, ASR/TTS and SOME/IP car control. **None of that code runs on
ID6/NBT Evo**: this is a signed NBTFoundry `.nbt` **native C++** app. What is
carried over is the architecture, not the implementation.

| ID7 assistant | ID6 / this app |
| --- | --- |
| fixed tool allow-list, anti-hallucination rules | fixed signed `--bridge-cds` allow-list, strict number parsing |
| `query_vehicle_status` | `nbt::app::CarData` read-only query |
| LLM + ASR + TTS over the internet | pre-generated PCM clips, offline, no ASR/LLM |
| SOME/IP writes for climate, lights, seats | none — read-only by design |
| answer on the screen | spoken number plus the value on the iDrive screen |

The four `answer` phrases come from `tools/gen_answers.py` and the 24 `status`
clips (labels, digits, minus/dot, units, "no data") from
`tools/gen_status_speech.py`. Both use Microsoft Edge online neural TTS once,
then embed 16 kHz mono PCM for this project's own private, non-commercial use;
the head unit itself never needs a network connection or a speech engine.

## Build

Coding agents: [AGENTS.md](AGENTS.md).

Needs the NBT App SDK next to this repository (`../sdk`, or `NBT_SDK_DIR`),
gcc, Python 3, and the X11, EGL and GLESv2 development files; Xvfb for the
tests.

```sh
make -j"$(nproc)" host test test-asan check-static-init   # host binary and tests
./build/nbt-voice-ai-host                                    # on the desktop (X11); Escape closes it
```

The tests start the desktop build as NBT Manager does: a health check without
a window, then a launch under Xvfb. The package test needs NBT Manager's
checkout (`../manager`, or `NBT_MGR_DIR`) with `nbt-verify` built
(`make -C ../manager host`); it is skipped without.

Head unit, with the NBT toolchain (`make -C ../sdk toolchain` once):

```sh
make -j"$(nproc)" native                              # build/nbt-voice-ai-native
make native-check                                     # kdMain + car imports (with CAR_SYSROOT)
make vm-test                                          # in the SDK's VM
make APP_KEY=/path/to/apps-signing-key.pem package    # build/voice-ai-<version>.nbt
```

`release/package.args` describes the package: the id, the capabilities and
the settings. `release/sdk.ref` is the SDK commit CI and releases build
against. `make notice` writes `legal/NOTICE.txt`; `make test` fails when it
lags.

## Your own key

Without NBTFoundry's apps key, sign with a key of your own and add it to your
car once (an NBT Manager with developer keys):

```sh
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out ~/.nbt/voice-ai-key.pem  # keep it private
openssl pkey -in ~/.nbt/voice-ai-key.pem -pubout -out release/developer-public.pem
make APP_KEY=~/.nbt/voice-ai-key.pem package
```

- **On the car:** copy `release/developer-public.pem` to the phone; in the
  NBT Manager app, Car › Manage › Developer keys › Pick a key file, then
  confirm the same fingerprint on the car. Packages signed with that key then
  install from the phone.
- **Releases from CI:** the private key, base64, as `APPS_SIGNING_KEY` in the
  `release` environment, and `public-key: release/developer-public.pem` under
  `with:` in `.github/workflows/release.yml`.

## The form

An application reaches the head unit in one of three forms. `FORM` in the
`Makefile` names it; `vm-test` and `package` follow it.

| `FORM` | For | Builds | Package |
| --- | --- | --- | --- |
| `module` (the default) | code that is not GPL or LGPL: NBT Manager's `nbt-runner` loads it into its own process | `make module`, `build/nbt-voice-ai.so` | bridge 1.7, `runner` |
| `guest` | GPL or LGPL code, even one file: `nbt-runner` starts it as its child process | `make guest`, `build/nbt-voice-ai.guest` | bridge 1.7, `runner` |
| `native` | a program that needs the car's own libraries, other processes or sockets, without the runner: NBT Manager starts it itself | `make native native-check`, `build/nbt-voice-ai-native` | bridge 1.19, no `runner` |

For another form than `module`: set `FORM` in the `Makefile` and the last two
lines of `.github/workflows/release.yml`; for `native`, also move
`release/native.args`'s lines into `release/package.args`. `APP_LICENSE` in
the `Makefile` names the licence of every linked object: the link refuses GPL
or LGPL code in a module.

## Releases

`.github/workflows/ci.yml` runs the host tests, the same under ASan/UBSan and
the head-unit builds on every push and pull request. A `vX.Y.Z` tag runs
`.github/workflows/release.yml`: NBT Manager's application release workflow
builds the payload, signs it with the apps key after a maintainer approves
the run (the `release` environment, secret `APPS_SIGNING_KEY`) and publishes
`voice-ai-X.Y.Z.nbt`, sequence `X*1000000 + Y*1000 + Z`. Before the tag, write
`release/notes/X.Y.Z.md`: what the release changes for a car owner (headings
`### New`, `### Improved`, `### Fixed`, `### Changed`, `### Good to know`). The
build fails without it, and it tops the release's page.

## License

Copyright (c) 2026 Fabien Poussin. Original code, tests, build scripts and
documentation are licensed under **MPL-2.0**; see [LICENSE](LICENSE).

Original NBTFoundry logos and artwork are MPL-2.0; copyright permission for
artwork does not grant trademark rights or imply endorsement by BMW AG.

See [legal/README.md](legal/README.md) for third-party license notices.
