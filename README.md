# Gocator

Gocator is a C++17 acquisition and configuration facade for LMI Gocator sensors using the GoPxL SDK.

## Capabilities

- Discover sensors and open a connection by IP address or `address:port` target.
- Receive `GoDataSet` image, profile or surface payloads through registered callbacks.
- Configure scan length, scan mode, exposure, intensity, and uniform spacing.
- Read parameter schemas and values or write individual scanner and sensor parameters through the REST resources; scanner resources include firmware-exposed motion and alignment settings.
- Preserve schema-provided numeric precision and increments in the typed parameter descriptors consumed by the host device panel, including sub-unit spacing values.
- Ship a Playground Plugin SDK v1 device package (`playground_add_device_plugin()`): the standard host panel shows System/Scanner/Sensor parameters with their schema groups, levels and units, and capture runs Live or as a Single dataset.
- Subscribe the Scanner and Sensor resources while connected: setting changes made by another client (or a scan-mode change that adds/removes leaves) refresh the declared parameters instead of being read from a stale cache.

## Requirements

- CMake 3.20 or newer for the core (CMake 3.24 or newer for the Plugin SDK) and a C++17 compiler.
- A GoPxL SDK whose headers and libraries match the target operating system, architecture, compiler, and build configuration.
- The installed Playground Plugin SDK when the Playground device plugin is built; SDK 1.0 ships source and neither its support code nor the plugin needs Qt. The optional module tests use Qt 6 Test and Network.

The repository-local SDK layout is documented in [GoPxL-SDK/README.md](GoPxL-SDK/README.md). Set `GOPXL_SDK_DIR` to another compatible SDK root when necessary. Automatic selection supports only the architectures represented by the bundled directories and resolves Debug separately under multi-config generators. `GOPXL_PLATFORM_DIR` overrides the automatic directory for every configuration; the caller is then responsible for supplying a configuration-compatible SDK directory.

Consumers that stage SDK runtimes can read `GOCATOR_GOPXL_SDK_DIR`, `GOCATOR_GOPXL_PLATFORM_DIR`, `GOCATOR_GOPXL_PLATFORM_DIR_DEBUG`, and `GOCATOR_GOPXL_PLATFORM_DIR_RELEASE` from the `gocator_core` target. These properties are the module-owned selection result; consumers must not duplicate the platform map.

## Integration

```cmake
add_subdirectory(path/to/Gocator/C++ Gocator-build)
target_link_libraries(consumer PRIVATE gocator_core)
```

Configuring the core never searches for or links Qt. There is no widget target: the Playground device package is widget-free and the host device panel owns discovery, connect, Single, Live and feature browsing. The scan settings the retired widget applied before a grab are ordinary typed parameters; a consumer writes them through the same `setParameterValue` route before `source.start`.

The optional Playground adapter is disabled by default. Enable `GOCATOR_BUILD_PLAYGROUND_ADAPTER` only when the neutral GraphicsEngine contract target is available (the installed Plugin SDK provides it). Consumers that want owned frames link `Gocator::PlaygroundAdapter` and call `GocatorDataSetGraphicsFrameAdapter::fillFrame()` on a `GraphicsFrameBuilder`; GDP interpretation stays there.

The Playground device plugin is built against the installed Plugin SDK v1 with one `playground_add_device_plugin()` call in `C++/CMakeLists.txt`. Enable `GOCATOR_BUILD_PLAYGROUND_PLUGIN` (which enables the adapter) and point `CMAKE_PREFIX_PATH` at the installed SDK. The plugin sources include only `<Playground/DevicePlugin.h>`, the neutral GraphicsEngine headers and vendor headers; the Playground worker runtime owns the device thread, Single, busy refusal, lifetimes and log limits.

### GoPxL image spatial facts

The original source and its referring Image carry `gocator.imageResolutionX/Y`, `gocator.imageOffsetX/Y`,
`gocator.imageFlippedX/Y`, `gocator.imageColumnBased`, `gocator.imageSpaceType`, and the SDK's
`gocator.imageHasTransform` flag and matrix elements (`gocator.imageTransformXX` through `ZT`) when present.
These are raw accessor values, not an assertion that the image is calibrated. GoPxL does not expose a unit
or explicit presence flag for image resolution/offset through this C++ interface; vendor `k64F_NULL` and
nonfinite values are omitted, as is a wholly zero report. Other finite values are retained as double (without a unit), and flags do not cause a second flip or transpose.
The [GoPxL Script Tool image contract](https://ap.lmi3d.com/manuals/gopxl/gopxl-1.5/en-US/LMIConfocalLineProfiler/Content/Inspect_toolTopics/Script.htm)
can explicitly distinguish pixel and millimetre units, but this bundled C++ GDP interface does not expose that choice.
The adapter therefore leaves the neutral Image physical grid absent and does not convert the matrix to a pose
until the emitted unit and coordinate convention are established by the device contract.

### Gocator calibrated point validity

For an explicit calibrated XYZ surface or XZ profile, the height measurement requires a valid point: a null X/Y invalidates the corresponding height in Range analysis and the read-only height view. The original coordinate codes remain independently readable, including a finite Z beside a null X/Y. The mask is generated only if such a mixed tuple has been received; missing samples remain invalid and a measured zero remains valid. Uniform Z-only grids and auxiliary intensity retain their independent validity. This restores the pre-channel-refactor product policy; it does not claim that all GoPxL firmware guarantees a mixed-null tuple has the same meaning.

## Acquisition Contract

```cpp
#include "Gocator.h"

Gocator sensor;
const auto devices = sensor.discoverDevices();
if (!devices.empty()) {
    const auto& target = devices.front();
    const std::string targetId = target.address + ":" + std::to_string(target.controlPort);
    if (sensor.open(targetId)) {
        sensor.setScanMode(Gocator::SurfaceMode);
        sensor.registerGrabCallback(
            [](const GoPxLSdk::GoDataSet& dataSet, std::size_t sequence) {
                // Consume dataSet during this callback.
            });
        sensor.grab();
    }
}
```

Grab callbacks run on the module's receive path. Keep callbacks bounded and dispatch connection or acquisition commands to another thread so the receive path can finish before Stop or Disconnect drains it. Avoid synchronous logging or GUI access there. `grab()` returns whether reception started, including finite grabs that finish before the caller observes the grabbing state. Disconnect settles the local connection and GDP state before publishing status changes. If device Stop fails, `close(true)` reports that failure after disconnecting. A timed-out Stop is never resent during teardown. Frame delivery snapshots an immutable atomically replaced `FrameConsumer` slot at the delivery point, so clearing or replacing the consumer does not destroy captures retained by an invocation already in flight; only installation allocates.

Each delivered `GraphicsFrame` carries its identity in the frame metadata and its capture information on every image and range. `metadata.frameIndex` is the stamp frame index, 0 included; without a stamp it stays unset and Playground numbers the frame. `metadata.frameId` is the same number as text (falling back to the primary message dataset id) and the frame attribute `gocator.datasetId` holds the primary message dataset identifier. `metadata.sourceName` stays unset; the SDK fills it at delivery. A dataset identifier is never reported as the sensor frame ID or timestamp, and host time is never substituted.

| Capture information | Source |
| --- | --- |
| `time` | Stamp timestamp on `GraphicsClock::Device`. The GoPxL SDK headers state no unit for it, so `ticksPerSecond` is 0 and the ticks only give an order. |
| `ExposureTime` (us) | `Exposure()` of the image, profile or surface message, which the headers give in nanoseconds. Absent when the message reports zero. |
| `EncoderValue` | `Encoder()` of the stamp. |
| `camera.vendor` | `LMI Technologies`. |
| `camera.model`, `camera.serialNumber` | The only entry of `/scan/visibleSensors/`, read once when a capture starts. Empty when none or several sensors are visible, because nothing says which of several produces the data. A serial number of `0` is left empty. |

Stamp values are present only when the dataset contains a stamp message; absent values stay unset and valid zero values are retained.

Parameter schema, data, and write methods perform synchronous REST requests. A GUI or latency-sensitive consumer must move those calls off its event thread and define its own timeout and cancellation behavior.

## Messages

The module writes nothing to the console. `Gocator::setLog()` receives, for all instances, the messages that no call returns or throws: failures of callbacks, subscriptions, automatic stops and discovery exclusions, plus the notices that a capture attaches to a running system or takes a replay source. Without a receiver they are dropped. The device plugin routes them to the Playground log.

## SDK coverage and control semantics

The module follows the bundled GoPxL SDK public contracts. It does not infer
software-trigger REST routes from other Gocator SDK generations.

| GoPxL capability | Module integration |
| --- | --- |
| Discovery, connect/disconnect, GDP reception, `Start`/`Stop` | Existing acquisition facade and controls. Live keeps reception active; the configured sensor trigger source determines when data arrives. |
| `RunningState` | `systemState()` and the read-only System / Running state tree field. This is the sensor state, distinct from the local GDP grabbing flag. |
| `QuickEditEnabled`, `EnableQuickEdit`, `DisableQuickEdit` | `systemState()`, `setQuickEditEnabled()` and System / Quick edit. This suppresses recalculation of existing scan data during edits; it is not a trigger or acquisition mode. No automatic enable/disable is performed. |
| Resource schema/data/`SetJson` | Scanner and Sensor feature trees; boolean, signed 64-bit integer, floating-point, string and enumeration values. Object read-only access is inherited and JSON-pointer tokens are escaped. |
| `Client`, managed `Resource`/`ResourceManager`, `SensorPath`, disconnect handlers | SDK infrastructure; arbitrary resource traversal, subscriptions, multi-sensor selection and automatic disconnect recovery are not exposed as consumer commands by this facade. |
| Software trigger | No dedicated command in the supported `GoSystem` API. No inferred REST endpoint or simulated trigger is added. |

The Plugin SDK v1 device declares three parameter scopes with the same names and JSON-pointer parameter names as before: `System` (`runningState`, read-only choice `ready`/`running`/`conflict`, and `quickEditEnabled`, a writable boolean that suppresses recalculation of existing scan data during edits; it is not a trigger or acquisition mode, and no automatic enable/disable is performed), `Scanner` and `Sensor` (every schema leaf with its group path, visibility level, unit, bounds, step and enum choices; read-only leaves, inherited or direct, cannot be written). There are no commands: GoSystem exposes no software trigger, and none is inferred. Parameters and writes work during Live and Single; the sensor decides whether a write is accepted while running, and a refused write keeps the GoPxL reason (an uncertain dispatch is reported as failed with unknown effect).

While connected, the plugin subscribes the Scanner and Sensor resources (and, best-effort, `/system`). A notification arrives on a vendor thread under a vendor lock; the plugin only queues a refresh with `runLater()` on its device thread, drops the vendor cache, and redeclares that scope, so leaves that appear or vanish (for example after a scan-mode change) and values changed by another client are picked up without polling. Unsubscribing happens before `close()` returns, and a disconnect reported by `GoSystem::SetDisconnectHandler` ends the session as lost; a close or stop the plugin started itself is not reported as a loss. The scan engine id is detected once per connection and cached, and parameter reads take values from the cached resource document with `GoJson::At` (one fetch per scope per read sweep) instead of re-reading the engine or re-parsing per parameter. If a read of a scope fails or finds no parameters, a line in the panel says why, and the scope is read again once a second until that works; subscriptions drive everything after that.

Discovery lists every GoPxL instance, also several on one computer. The device id depends only on what an endpoint announces: model, serial number and a control port other than the default one, or the endpoint with its port for virtual and serial-less sensors. A GoPxL application announces its sensor separately; the search uses that answer to show the model and serial number beside the application. The details contain the connect address with a non-default control port. A typed `address` or `address:port` resolves through `findDevice()`: for an address without a port at which no sensor is known yet, the plugin searches first, because a GoPxL service can answer on the default port while the sensor of the same computer uses another one. It then connects once to check that a sensor answers, disconnects, and returns the entry that a search shows for this endpoint. It uses the identity from the connection only when no search reaches the endpoint. Acquisition follows the SDK lifecycle over the same facade: Live and Single both call `grab()`; the SDK ends a Single at the first delivered frame or failed frame and then stops. A dataset with no usable image or range fails that frame with the reason instead of leaving Single waiting. An already-running GoPxL system is attached without changing its GDP output configuration, and stop only stops the sensor when this session started it, so a second client (or emulator replay started elsewhere) keeps running. Output preparation, enable and registration failures that do not stop the capture are log warnings naming the stage; a preparation failure still fails the grab with its reason.

When a GoPxL PC instance or Emulator replays data without a scan engine, output setup selects one authoritative data source instead of a scanner output. It prefers profile range sources, falls back to surface range sources, and uses an image source only when no range source exists. When a dataset contains a usable range candidate and a valid image, the adapter publishes both in one `GraphicsFrame` whose source components share one frame allocation; damaged parts still publish their original source component and warning. Each GDP message keeps one source component with its readable SDK array bytes, reported format identity, row stride, dataset/component IDs and calibration attributes. Standard and documented legacy image formats refer to that component without repacking, byte swapping, row padding or copying; an unreadable format keeps only its source component. A refused storage plan (`ClassRefused`, `Capacity`, `NoReadyCredit`) drops the whole frame once. Mono, Bayer, RGB/BGR, RGBA/BGRA and YCbCr formats use their GraphicsEngine standard channels, including the GEV 12-packed layouts. An SDK array is not a reconstruction of transport framing or wire padding. A short payload keeps its declared grid, and samples beyond the readable bytes are invalid; a padded row stride is preserved. The capture information of a short message, and of the image or Range that shows it, has `incomplete` (true), `receivedBytes` and `expectedBytes`, as "Incomplete and assumed samples" of the Plugin SDK guide defines them for all plugins. The expected bytes follow from the declared size and the row stride of each delivered array, and a Range counts its heights and its intensity together. A message without a usable declared size is measured by the size of its own arrays. Only a part with no bytes at all is absent. Uniform surfaces and profiles declare signed 16-bit height channels calibrated by double resolution and offset with `-32768` as the invalid value; intensity is a separate channel with its own type. Surface point clouds refer to interleaved coordinate channels with per-axis calibration and null codes; profile point clouds refer to X/Z channels and compute the zero Y row with provenance. A uniform surface or profile states physical X/Y (`UniformPhysical`) only when its message gives the distances, both for a surface and X for the single row of a profile, and is a `PixelGrid` otherwise; a point cloud is `ExplicitXY` and states no scale or offset. Discovered control ports are retained for address-based connections; an unknown address uses the GoPxL default control port, while an address with multiple non-default endpoints requires an explicit port.

Every anomaly is counted in a fixed-capacity per-dataset record (`GocatorFrameAnomalies`, eight observations per side plus per-reason overflow counters, no per-frame allocation) and logged as a warning by the device plugin: a dataset without a supported range message, an absent part, a part that was fitted (unsupported format, short buffer, stride or grid mismatch, odd width, wrong pixel size) and a refused destination. The retained flags tell whether the frame, image and range were published. Single reports each observed anomaly; Live samples the first and every hundredth occurrence per reason. These observations are independent of output setup failures.

## Validation

`GOCATOR_BUILD_TESTS=ON` builds the core tests (output preparation, selection, connection state), the frame-adapter tests and the plugin-logic tests (parameter tree flattening/encoding, catalog identity, anomaly-warning admission, closed-device subscription calls). All tests run offscreen and need no sensor. A successful build establishes only compile/link compatibility; discovery, REST configuration, profile/surface payloads, subscription delivery, reconnect behavior, and throughput require validation with the intended SDK package and sensor firmware (or the GoPxL emulator on Windows).

## Emulator validation on Windows

The GoPxL emulator (virtual 4021-class sensor) runs only on Windows; the steps
below need that machine and are not run by CI. Start the emulator, load a
recording and press Play, then build the plugin as below and open it in
Playground (type the emulator `address` or `address:port` if broadcast
discovery cannot reach it):

- Discovery/typed address: the sensor appears once with a model+serial id and
  its address in the details; a wrong port ends as "not found" after the
  vendor connect timeout.
- Parameters: System/Scanner/Sensor leaves show with groups, units and
  bounds. Change exposure in the second client: the value follows within
  about a second without reopening. Change scan mode there: leaves appear or
  vanish in the panel, the session stays open.
- Live: frames arrive and the 3D view updates. Local Stop never pauses the
  emulator replay. A dropped connection ends the session as lost.
- Single: exactly one dataset is delivered and capture stops. A dataset with
  no usable image/range fails Single at once with that reason.
- Second session to the same emulator while the first is Live: it attaches
  without a duplicate-start refusal, and stopping it leaves the first running.
- Write one harmless parameter (for example exposure), read it back and
  restore it. Never write firmware, applets, network settings or user sets.

## Installed consumer SDK plugin build

Build the plugin project using this repository alone, an installed Plugin
SDK and its (bundled) vendor SDK. No Playground checkout, consumer source tree
or Qt is needed to build the package. Use a Qt 6 test kit for the optional
module tests.

Package only (no Qt required):

```sh
cmake -S C++ -B build/plugin -DCMAKE_BUILD_TYPE=Release -DCMAKE_CONFIGURATION_TYPES=Release "-DCMAKE_PREFIX_PATH=<PluginSDK>" -DGOCATOR_BUILD_PLAYGROUND_PLUGIN=ON -DGOCATOR_BUILD_TESTS=OFF
cmake --build build/plugin --config Release --parallel 4
```

Independent module tests with a Qt kit:

```sh
cmake -S C++ -B build/plugin-tests -DCMAKE_BUILD_TYPE=Release -DCMAKE_CONFIGURATION_TYPES=Release "-DCMAKE_PREFIX_PATH=<PluginSDK>;<Qt-prefix>" -DGOCATOR_BUILD_PLAYGROUND_PLUGIN=ON -DGOCATOR_BUILD_TESTS=ON
cmake --build build/plugin-tests --config Release --parallel 4
QT_QPA_PLATFORM=offscreen ctest --test-dir build/plugin-tests -C Release --output-on-failure
```

Supply the existing vendor SDK options when it is not in the documented default
location. The generated package is `build/plugin/packages/Release/plugins/gocator/current`.
It includes the manifest, icon, SDK identity and the GoPxL runtime libraries
under `runtime/`; the former package-only `ui/DevicePanel.qml` is gone because
the SDK standard panel replaces it, and the release-only build stages the
Release vendor libraries. Use a fresh build directory or explicitly update
`PlaygroundPluginSDK_DIR` when selecting another SDK. This Release software
gate does not establish physical-device, Debug or cross-platform acceptance.
Set `CMAKE_BUILD_TYPE=Release` for a single-configuration generator. The staged
package links no Qt, `Playground::UI` (DesignSystem) library or OpenGL; check
its binaries with `otool -L` on macOS, `readelf -d` on Linux or `dumpbin` on
Windows.

### Pinned published SDK validation (standalone repository)

After the SDK is published, run the independent consumer entry point from a
Gocator checkout, with Python 3.11+, CMake/Ninja, the native Release toolchain
(MSVC x64 on Windows, Apple Clang arm64 on macOS), the repository's bundled
GoPxL SDK and a Qt 6 kit for owner tests:

```sh
python3 -B .github/scripts/check_published_sdk.py --qt-prefix "<Qt-prefix>"
```

It pins `v1.0.0-sdk` on `Minu-Park/Basler-Playground` in source (no `latest`,
Playground checkout, credentials, or draft fallback). It checks the exact
stable public release, downloads `sdk-artifacts.json` and its exact ZIP,
verifies the SHA-256 before fresh extraction, checks the installed content
index and clean Release build identity, and uses only that extracted SDK for
CMake. It runs the complete Gocator core and SDK owner-test roster and stages
`build/published-sdk/plugin/packages/Release/plugins/gocator/current`.
The staged `sdkCoreVersion` and `minimumCoreVersion` must both equal the SDK
version; the staged build identity must match the verified extracted SDK.
The staged module, icon and GoPxL runtime libraries are checked, and private
Qt runtime files are refused. A future 1.x SDK upgrade is a reviewed change
to the pinned `SDK_VERSION`, not an implicit newer download. Choose a fresh
`--build-dir` for subsequent runs.

A locally prepared candidate can use the same verifier and build entry point
by providing the directory containing the release-format manifest and archive:

```sh
python3 -B .github/scripts/check_published_sdk.py --local-release-dir "<candidate-files>" --build-dir build/local-sdk-candidate --qt-prefix "<Qt-prefix>"
```

This is explicitly local candidate evidence, not public-release acceptance;
the override is unavailable in hosted CI. The independent
`Gocator Published SDK Validation` workflow is manual-only until the exact SDK
is published and the owner separately approves activation. The macOS job uses
Apple Silicon because that is the bundled GoPxL target; it is release-consumer
validation, not a new routine Core PR merge gate. Existing Gocator Core CI
runs the new offline verifier fixtures without downloading the SDK; its Core
build/tests and Playground integrated pinned-consumer lane stay unchanged.
Linux remains a development test, not a released Playground binary.

This entry point stages a package for validation; it does not publish tags,
GitHub releases, catalog entries, or runtime archives. The GoPxL SDK files
remain governed by the vendor license and compatibility matrix; validating
package contents does not grant redistribution rights. Public package release
and the target Core/GoPxL firmware compatibility and physical acquisition
checks remain separate owner decisions.
