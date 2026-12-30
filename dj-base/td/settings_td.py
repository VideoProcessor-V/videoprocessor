"""settings_td.py: TD settings registry loader, validator, preset resolver, and single-slot ablation builder.

Compatible with `dj-base`'s `cache.StageCache` (exposes identical `switches_up_to_station` API)
so TD reuses the exact same stage-cache implementation without duplicating a single line.
Enforces Entry #20 fixed slot order (`SLOT_ORDER`) and strict `[0.0, 1.0]` `band_max` validation.
"""
from __future__ import annotations

import copy
import json
import math
import os
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple

from td.slots_td import (
    BAND_MAX_DEFAULT,
    PROTECT_FLAGS,
    SLOT_ORDER,
    expand_motion_dial_modes,
    is_band_max_default,
    normalize_motion_dial_value,
    validate_band_max,
)

TD_REGISTRY_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "settings_td.json")
VALID_TD_STATES = ("proven", "in test", "out", "planned")
VALID_TD_STATIONS = (1, 2, 3, 4, 5)
REQUIRED_TD_PRESETS = ("OFF", "CORE", "ENGINE")


@dataclass(frozen=True)
class TdRuleSpec:
    name: str
    station: int
    type: str
    default: Any
    off_value: Any
    ablate_in_best: bool
    reason: str
    state: str
    test_places: Tuple[str, ...]
    result: str
    choices: Optional[Tuple[Any, ...]] = None
    min_value: Optional[float] = None
    max_value: Optional[float] = None
    slot: Optional[str] = None


class TdSettingsRegistry:
    """Validated view of `settings_td.json` enforcing one-switch-one-station across T1..T5 & Entry #20 slot order."""

    def __init__(self, path: str = TD_REGISTRY_PATH):
        self.path = path
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
        self.raw = raw
        self.stations: Dict[int, str] = {int(k): str(v) for k, v in raw["stations"].items()}
        if tuple(sorted(self.stations.keys())) != VALID_TD_STATIONS:
            raise ValueError(f"Expected TD stations {VALID_TD_STATIONS}, got {sorted(self.stations.keys())}")

        self.slot_order: Tuple[str, ...] = tuple(str(s) for s in raw.get("slot_order", SLOT_ORDER))
        if self.slot_order != SLOT_ORDER:
            raise ValueError(f"Expected fixed TD slot_order {SLOT_ORDER}, got {self.slot_order}")

        self.rules: Dict[str, TdRuleSpec] = {}
        for entry in raw["rules"]:
            name = str(entry["name"])
            if name in self.rules:
                raise ValueError(f"Duplicate switch in TD settings registry: {name!r}")
            st = int(entry["station"])
            if st not in VALID_TD_STATIONS:
                raise ValueError(f"TD switch {name!r} has invalid station {st}; must be in 1..5")
            state = str(entry["state"])
            if state not in VALID_TD_STATES:
                raise ValueError(f"TD switch {name!r} has invalid state {state!r}; must be in {VALID_TD_STATES}")
            result = str(entry.get("result", ""))
            if state == "out" and not result.strip():
                raise ValueError(f"TD switch {name!r} has state='out' but missing 'result'")
            if state == "out" and entry["default"] != entry["off_value"]:
                raise ValueError(f"TD switch {name!r} has state='out' so default must equal off_value")
            slot_val = str(entry["slot"]) if entry.get("slot") else None
            if slot_val is not None and slot_val not in SLOT_ORDER:
                raise ValueError(f"TD switch {name!r} references unknown slot {slot_val!r}")
            spec = TdRuleSpec(
                name=name,
                station=st,
                type=str(entry["type"]),
                default=copy.deepcopy(entry["default"]),
                off_value=copy.deepcopy(entry["off_value"]),
                ablate_in_best=bool(entry.get("ablate_in_best", False)),
                reason=str(entry["reason"]),
                state=state,
                test_places=tuple(entry.get("test_places", [])),
                result=result,
                choices=tuple(entry["choices"]) if "choices" in entry else None,
                min_value=float(entry["min_value"]) if "min_value" in entry else None,
                max_value=float(entry["max_value"]) if "max_value" in entry else None,
                slot=slot_val,
            )
            self.rules[name] = spec

        self.presets: Dict[str, Dict[str, Any]] = copy.deepcopy(raw["presets"])
        for req_preset in REQUIRED_TD_PRESETS:
            if req_preset not in self.presets:
                raise ValueError(f"Missing required TD preset {req_preset!r} in {path}")
        for pname in self.presets:
            self.resolve_preset(pname)

    def rules_for_station(self, station: int) -> List[TdRuleSpec]:
        if station not in VALID_TD_STATIONS:
            raise ValueError(f"Invalid TD station {station}; expected 1..5")
        return [r for r in self.rules.values() if r.station == station]

    def rules_for_slot(self, slot: str) -> List[TdRuleSpec]:
        if slot not in SLOT_ORDER:
            raise KeyError(f"Unknown TD slot {slot!r}; expected one of {SLOT_ORDER}")
        return [r for r in self.rules.values() if r.slot == slot]

    def rule_station(self, name: str) -> int:
        if name not in self.rules:
            raise KeyError(f"Unknown TD switch: {name!r}")
        return self.rules[name].station

    def _coerce(self, spec: TdRuleSpec, val: Any) -> Any:
        if spec.type == "bool":
            if isinstance(val, bool):
                return val
            if isinstance(val, int):
                if val in (0, 1):
                    return bool(val)
                raise ValueError(f"Invalid bool int value {val!r} for TD switch {spec.name!r} (expected 0 or 1)")
            if isinstance(val, float):
                raise ValueError(f"Float {val!r} is not valid for bool TD switch {spec.name!r}")
            s = str(val).strip().lower()
            if s in ("1", "true", "yes", "on"):
                return True
            if s in ("0", "false", "no", "off"):
                return False
            raise ValueError(f"Invalid bool value {val!r} for TD switch {spec.name!r}")
        if spec.type == "int":
            if isinstance(val, bool):
                raise ValueError(f"Boolean {val!r} is not valid for int TD switch {spec.name!r}")
            v = int(val)
            if spec.min_value is not None and v < int(spec.min_value):
                raise ValueError(f"TD switch {spec.name!r}={v} < min {int(spec.min_value)}")
            if spec.max_value is not None and v > int(spec.max_value):
                raise ValueError(f"TD switch {spec.name!r}={v} > max {int(spec.max_value)}")
            return v
        if spec.type == "float":
            if isinstance(val, bool):
                raise ValueError(f"Boolean {val!r} is not valid for float TD switch {spec.name!r}")
            v = float(val)
            if not math.isfinite(v):
                raise ValueError(f"Non-finite value {val!r} not allowed for TD switch {spec.name!r}")
            if spec.min_value is not None and v < spec.min_value:
                raise ValueError(f"TD switch {spec.name!r}={v} < min {spec.min_value}")
            if spec.max_value is not None and v > spec.max_value:
                raise ValueError(f"TD switch {spec.name!r}={v} > max {spec.max_value}")
            return v
        if spec.type == "enum":
            s = str(val).strip()
            if spec.choices and s not in spec.choices:
                raise ValueError(f"Invalid value {s!r} for TD switch {spec.name!r}; choices={spec.choices}")
            return s
        if spec.type == "band_triad":
            return validate_band_max(val)
        if spec.type == "motion_dial":
            return normalize_motion_dial_value(val)
        return val

    def validate_switches(self, switches: Dict[str, Any]) -> Dict[str, Any]:
        out: Dict[str, Any] = {name: copy.deepcopy(spec.default) for name, spec in self.rules.items()}
        for k, v in switches.items():
            if k not in self.rules:
                raise KeyError(f"Unknown TD switch {k!r} not in settings_td.json")
            spec = self.rules[k]
            coerced = self._coerce(spec, v)
            if spec.state == "out" and coerced != spec.off_value:
                raise ValueError(f"TD switch {k!r} has state='out' and cannot be enabled ({spec.result})")
            out[k] = coerced
        return out

    def resolve_preset(
        self,
        preset_name: str,
        overrides: Optional[Dict[str, Any]] = None,
    ) -> Tuple[str, Dict[str, Any]]:
        if preset_name not in self.presets:
            raise KeyError(f"Unknown TD preset {preset_name!r}; available={list(self.presets)}")
        p = self.presets[preset_name]
        engine = str(p["engine"])
        merged: Dict[str, Any] = {}
        if "inherits" in p:
            _, base_sw = self.resolve_preset(p["inherits"])
            merged.update(base_sw)
        merged.update(copy.deepcopy(p.get("switches", {})))
        if overrides:
            merged.update(overrides)
        return engine, self.validate_switches(merged)

    def switches_up_to_station(self, switches: Dict[str, Any], max_station: int) -> Dict[str, Any]:
        """Return ONLY switches belonging to TD stations T1..T(max_station) (StageCache key contract)."""
        if max_station not in VALID_TD_STATIONS:
            raise ValueError(f"Invalid TD station {max_station}; expected 1..5")
        return {
            name: switches[name]
            for name, spec in sorted(self.rules.items())
            if spec.station <= max_station
        }

    def switches_for_station(self, switches: Dict[str, Any], station: int) -> Dict[str, Any]:
        if station not in VALID_TD_STATIONS:
            raise ValueError(f"Invalid TD station {station}; expected 1..5")
        return {
            name: switches[name]
            for name, spec in sorted(self.rules.items())
            if spec.station == station
        }

    def ablation_configs_for_switches(
        self,
        base_switches: Dict[str, Any],
        *,
        base_label: str = "BASE",
    ) -> List[Tuple[str, str, int, Dict[str, Any]]]:
        """Single-slot leave-one-out ablation builder (Entry #20, matching dj-base's ablation convention).

        Walks the fixed `SLOT_ORDER` (`chooser`, `carry`, `band_max`, `motion_dial`, `protect`, `after`).
        For every active (non-off) slot (and each active individual `protect_*` switch), emits
        `(ablation_label, slot_or_switch_name, station_k, switches_with_only_that_slot_off)`.
        """
        sw_valid = self.validate_switches(base_switches)
        runs: List[Tuple[str, str, int, Dict[str, Any]]] = []

        for slot_name in self.slot_order:
            if slot_name == "protect":
                for pf in PROTECT_FLAGS:
                    spec = self.rules[pf]
                    if bool(sw_valid[pf]) != bool(spec.off_value):
                        sw_copy = copy.deepcopy(sw_valid)
                        sw_copy[pf] = copy.deepcopy(spec.off_value)
                        runs.append((f"{base_label}_without_{pf}", pf, spec.station, self.validate_switches(sw_copy)))
                continue

            spec = self.rules[slot_name]
            cur_val = sw_valid[slot_name]
            if slot_name == "band_max":
                is_off = is_band_max_default(cur_val)
            else:
                is_off = cur_val == spec.off_value
            if is_off:
                continue
            sw_copy = copy.deepcopy(sw_valid)
            sw_copy[slot_name] = copy.deepcopy(spec.off_value)
            runs.append((f"{base_label}_without_{slot_name}", slot_name, spec.station, self.validate_switches(sw_copy)))
            # Change #21: when motion_dial combines certainty+object_speed, also emit single-submode ablations
            if slot_name == "motion_dial":
                sub_modes = expand_motion_dial_modes(cur_val)
                if len(sub_modes) > 1:
                    for drop_m in sub_modes:
                        rem = [m for m in sub_modes if m != drop_m]
                        sw_sub = copy.deepcopy(sw_valid)
                        sw_sub[slot_name] = rem[0] if len(rem) == 1 else "+".join(rem)
                        runs.append(
                            (
                                f"{base_label}_without_motion_dial_{drop_m}",
                                f"motion_dial:{drop_m}",
                                spec.station,
                                self.validate_switches(sw_sub),
                            )
                        )

        return runs


def parse_td_set_args(set_items: Optional[List[str]]) -> Dict[str, Any]:
    """Parse CLI --set key=value (or comma-separated k1=v1,k2=v2) overrides.

    Supports `band_max=0.5/1.0/1.0` cleanly without splitting slash triads.
    """
    overrides: Dict[str, Any] = {}
    if not set_items:
        return overrides
    for raw_item in set_items:
        for token in str(raw_item).split(","):
            token = token.strip()
            if not token:
                continue
            if "=" not in token:
                raise ValueError(f"Expected key=value in --set, got {token!r}")
            k, v = token.split("=", 1)
            overrides[k.strip()] = v.strip()
    return overrides


_DEFAULT_TD_REGISTRY: Optional[TdSettingsRegistry] = None


def load_td_registry(path: str = TD_REGISTRY_PATH) -> TdSettingsRegistry:
    global _DEFAULT_TD_REGISTRY
    if path == TD_REGISTRY_PATH:
        if _DEFAULT_TD_REGISTRY is None:
            _DEFAULT_TD_REGISTRY = TdSettingsRegistry(path)
        return _DEFAULT_TD_REGISTRY
    return TdSettingsRegistry(path)
