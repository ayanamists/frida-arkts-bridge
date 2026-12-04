# Try the ArkTS bridge on HarmonyOS

The [Counter example](../examples/minimal-app/) is a small HarmonyOS App with
an embedded Frida Gadget. A host-side Python script loads the bridge into
Gadget, finds a live `Counter`, inspects its `value` field and calls
`counter.add(2)`.

## What you need

- An ARM64 HarmonyOS phone with HDC access and a development signing profile.
  The verified runtime is Mate 70 (CLS-AL30), firmware
  `6.1.0.135(SP8C00E120R9P8)`, OpenHarmony `6.1.1.120` with HongMeng Kernel
  `1.12.0`. Live heap selection uses private Ark runtime interfaces. See
  [live instance selection](../README.md#live-instance-selection) for the
  runtime compatibility checks and scope.
- DevEco Studio or DevEco Command Line Tools with the HarmonyOS SDK. The
  sample uses compile SDK `26.0.0` and was built with Command Line Tools
  `26.0.0.851`.
- A Linux build environment for the OHOS ARM64 Gadget and Python on the host.

## Build Gadget and the App

Build Gadget with the HarmonyOS fork of Frida 17.27.5. Follow its pinned
build instructions using the OHOS Native SDK. The build produces
`build/subprojects/frida-core/lib/gadget/frida-gadget.so`.
[HarmonyOS Gadget build](https://github.com/ayanamists/frida/blob/b17046cf31b030fc7ef7a56c9247be95be02bcf4/README.ohos.md#build)

```sh
git clone https://github.com/ayanamists/frida.git
git -C frida checkout b17046cf31b030fc7ef7a56c9247be95be02bcf4
# Build Gadget in frida/ using the linked instructions before continuing.

git clone https://github.com/ayanamists/frida-arkts-bridge.git
cd frida-arkts-bridge/examples/minimal-app
mkdir -p entry/libs/arm64-v8a
cp ../../../frida/build/subprojects/frida-core/lib/gadget/frida-gadget.so \
  entry/libs/arm64-v8a/libfrida-gadget.so
cp build-profile.template.json5 build-profile.json5
```

Open `examples/minimal-app` in DevEco Studio. Set up debug signing for your
device in the project's signing settings and build the HAP.
The default bundle ID is `com.example.fridaarktsdemo`. If you change it in
`AppScope/app.json5` for your signing profile, use that ID in the HDC commands.
With a signed build profile in place, the equivalent CLI build is below. The
App's CMake project builds the bridge library from the cloned bridge repo.

```sh
ohpm install --all
hvigorw --mode module -p product=default -p module=entry@default -p buildMode=debug assembleHap --no-daemon
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
```

## Run the probe

Unlock the phone and start the App from a stopped process with the explicit
Gadget launch parameter. The App loads Gadget with the [bundled configuration][config],
which selects QuickJS and `code_signing: "required"` and listens on the
device loopback address.

```sh
hdc shell aa force-stop com.example.fridaarktsdemo
hdc shell aa start -b com.example.fridaarktsdemo -m entry -a EntryAbility --ps fridaGadget required
hdc fport tcp:27042 tcp:27042
python3 -m venv .venv
.venv/bin/python -m pip install frida==17.27.5
(cd ../.. && npm ci && npm run build)
.venv/bin/python probe.py
```

A fresh process starts with `40`. The probe prints the Gadget code signing
policy and the value before and after the method call.

```json
{"policy": "required", "before": 40, "after": 42}
```

Run the probe again in the same App process to see `42` become `44`. The
[probe source](../examples/minimal-app/probe.js) shows the object API. The
simplest selector is `ArkTS.choose('Counter')`. To narrow by application
module, pass `{ name: 'Counter', module: 'entry' }`.

To try a different class in your own App, register its constructor with
`registerHeapType` on its ArkTS thread before loading Gadget. The example's
[EntryAbility][ability] shows the setup. Keep the Gadget launch entry in
your development build.

Stop the App and remove the forward when you finish.

```sh
hdc shell aa force-stop com.example.fridaarktsdemo
hdc fport rm tcp:27042 tcp:27042
```

[config]: ../examples/minimal-app/required.config.json
[ability]: ../examples/minimal-app/entry/src/main/ets/entryability/EntryAbility.ets
