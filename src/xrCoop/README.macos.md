# Testing xrCoop on macOS

The standalone target builds the session, transport, protocol, content rules and wire code with the vendored ENet Unix backend. It requires the macOS SDK, CMake 3.28 or newer, and Ninja for the commands below. Run from the repository root.

```sh
cmake -S src/xrCoop -B build/coop-core -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64
cmake --build build/coop-core
ctest --test-dir build/coop-core --output-on-failure
```

The pair test uses UDP port 44197 on loopback. It starts two processes, checks the handshake and bidirectional messages, disconnects, and reconnects. The other tests cover the session API, wire bytes and manifest fingerprints. No game installation is required.

The Windows solution keeps its Visual Studio project and BCrypt path. Both platforms encode file sizes as four little-endian bytes when computing the b73 manifest fingerprint. The Mac build uses Security.framework and CommonCrypto. The C++ callback guard catches C++ exceptions only.
