# control.renderer — Stage B1 `Vpv::Renderer` Subclass & `Vpv::HostAccess`

Implements `refs/112` patterns P2 (`friend struct Vpv::HostAccess;`) and P3 (`Vpv::Renderer : LibplaceboVideoRenderer`) so UI-thread virtual overrides (`Reset`, `ResetLiveQueue`, `OnDisplayChange`, `GetRenderStallStatus`, `QueryExtension`) and callback-gate lifetime protection (`OnVideoState`, `OnVideoFrame`, `Build`, `Retire`, `FinalizeRetirementForShutdown`) live outside Bill's `LibplaceboVideoRenderer.{h,cpp}`.

## Files
- `VpvHostAccess.h`: shared declaration of `struct Vpv::HostAccess` (0 Bill TU overhead).
- `VpvRenderer.h` / `VpvRenderer.cpp`: `Vpv::Renderer` subclass and `Vpv::CreateRenderer(...)` plugin factory entry point.

## Invariants
- `IVideoRenderer` stays primary non-virtual public base 0 of `LibplaceboVideoRenderer`, and `LibplaceboVideoRenderer` stays primary non-virtual public base 0 of `Vpv::Renderer` (`static_cast` and `dynamic_cast` in `LibplaceboPluginExports.cpp` remain offset-0 safe).
- `Vpv::Renderer` is `noexcept` destructible (`static_assert(std::is_nothrow_destructible_v<Vpv::Renderer>)`).
- `Vpv::CreateRenderer` checks `AttachedForCreate()` before touching `callback`, logging, or configuration paths.
