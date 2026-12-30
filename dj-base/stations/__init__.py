"""stations: The 7 fixed stations of the unified de-judder drawing reference (dj-base).

Station 1 — Time (station1_time.py)
Station 2 — Motion in (station2_motion_in.py)
Station 3 — Things and order (station3_things_order.py)
Station 4 — Motion of a thing (station4_thing_motion.py)
Station 5 — Background (station5_background.py)
Station 6 — Drawing (station6_drawing.py)
Station 7 — Picture limits and checks (station7_limits_checks.py)
"""
from contracts import (
    FRAME_FETCH_THING_BG,
    FrameFetchResult,
    FrameFetchVisibility,
)
from stations.frame_fetch import fetch_frame_place
from stations.station1_time import Clock, MirroredSource, run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import (
    STATION3_HOOKS,
    register_station3_hook,
    run_station3_things_order,
)
from stations.station4_thing_motion import run_station4_thing_motion
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import run_station7_limits_checks
from stations.pipeline import DejudderPipeline

__all__ = [
    "FRAME_FETCH_THING_BG",
    "FrameFetchResult",
    "FrameFetchVisibility",
    "fetch_frame_place",
    "Clock",
    "MirroredSource",
    "STATION3_HOOKS",
    "register_station3_hook",
    "run_station1_time",
    "run_station2_motion_in",
    "run_station3_things_order",
    "run_station4_thing_motion",
    "run_station5_background",
    "run_station6_drawing",
    "run_station7_limits_checks",
    "DejudderPipeline",
]
