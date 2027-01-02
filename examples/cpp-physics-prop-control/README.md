# C++20 Minimal Physics Observation & Exclusive Prop Control Example

Minimal standalone VISE C++20 plugin demonstrating [issue #734](https://github.com/letilav0/VISE/issues/734) on **GTA VI 1.0.2.1** using [`vise_game.hpp`](../../sdk/include/vise_game.hpp):

1. Observes a plugin-owned prop each tick via `vise::game::Physics::observe()`, cleanly distinguishing `ok`, `absent`, `no_physics_body`, and `unreadable`.
2. Acquires and renews an exclusive `vise::game::PropControlLease` with a bounded TTL (`2000 ms`).
3. Applies controlled velocity / center-of-mass forces while tracking pending work.
4. Safely releases control, restores original physics state, removes the prop, and confirms absence — including automatically on lease expiry or `vise_plugin_shutdown`.

## Build

```powershell
cmake -S examples/cpp-physics-prop-control -B D:/Temp/build-example-physics -A x64
cmake --build D:/Temp/build-example-physics --config Release
```

The built plugin lands in `D:/Temp/build-example-physics/modules/cpp_physics_prop_control.asi`.
