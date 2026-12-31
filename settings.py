"""settings.py: Single settings registry loader, validator, preset resolver, and ablation builder."""
from __future__ import annotations

import copy
import json
import math
import os
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple

REGISTRY_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "settings.json")
VALID_STATES = ("proven", "in test", "out", "planned")
VALID_STATIONS = (1, 2, 3, 4, 5, 6, 7)
VALID_CARD_FORMS = ("cells", "half size", "outline tiles", "needs all pixels", "not possible")
CARD_FORM_REQUIRED_STATIONS = (3, 4)


@dataclass(frozen=True)
class RuleSpec:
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
    never_in_best: bool = False
    never_in_rule_comparison: bool = False
    card_form: Optional[str] = None
    card_ms_est: Optional[float] = None
    card_ms_basis: str = ""


class SettingsRegistry:
    """Validated view of settings.json enforcing one-rule-one-station and out-rule removal."""

    def __init__(self, path: str = REGISTRY_PATH):
        self.path = path
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
        self.raw = raw
        self.stations: Dict[int, str] = {int(k): str(v) for k, v in raw["stations"].items()}
        self.rules: Dict[str, RuleSpec] = {}
        for entry in raw["rules"]:
            name = str(entry["name"])
            if name in self.rules:
                raise ValueError(f"Duplicate rule in settings registry: {name}")
            st = int(entry["station"])
            if st not in VALID_STATIONS:
                raise ValueError(f"Rule {name} has invalid station {st}; must be in 1..7")
            state = str(entry["state"])
            if state not in VALID_STATES:
                raise ValueError(f"Rule {name} has invalid state {state!r}; must be in {VALID_STATES}")
            result = str(entry.get("result", ""))
            if state == "out" and not result.strip():
                raise ValueError(f"Rule {name} has state='out' but is missing mandatory 'result'")
            if state == "out" and bool(entry["default"]):
                raise ValueError(f"Rule {name} has state='out' so its default MUST be false/off")
            if state == "planned" and entry["default"] != entry["off_value"]:
                raise ValueError(f"Rule {name} has state='planned' so its default MUST equal off_value")
            card_form: Optional[str] = None
            card_ms_est: Optional[float] = None
            card_ms_basis = str(entry.get("card_ms_basis", ""))
            if st in CARD_FORM_REQUIRED_STATIONS or "card_form" in entry:
                if "card_form" not in entry or not isinstance(entry["card_form"], str):
                    raise ValueError(
                        f"Station {st} rule {name!r} is missing mandatory 'card_form' "
                        f"(must be one of {VALID_CARD_FORMS})"
                    )
                card_form = str(entry["card_form"])
                if card_form not in VALID_CARD_FORMS:
                    raise ValueError(
                        f"Rule {name!r} has invalid card_form {card_form!r}; must be in {VALID_CARD_FORMS}"
                    )
            if st in CARD_FORM_REQUIRED_STATIONS or "card_ms_est" in entry:
                if "card_ms_est" not in entry or isinstance(entry["card_ms_est"], bool):
                    raise ValueError(f"Station {st} rule {name!r} is missing mandatory numeric 'card_ms_est'")
                card_ms_est = float(entry["card_ms_est"])
                if (not math.isfinite(card_ms_est)) or card_ms_est < 0.0:
                    raise ValueError(
                        f"Rule {name!r} has invalid card_ms_est {entry['card_ms_est']!r}; must be finite >= 0.0"
                    )
                if st in CARD_FORM_REQUIRED_STATIONS and not card_ms_basis.strip():
                    raise ValueError(f"Station {st} rule {name!r} is missing mandatory non-empty 'card_ms_basis'")
            spec = RuleSpec(
                name=name,
                station=st,
                type=str(entry["type"]),
                default=entry["default"],
                off_value=entry["off_value"],
                ablate_in_best=bool(entry.get("ablate_in_best", False)),
                reason=str(entry["reason"]),
                state=state,
                test_places=tuple(entry.get("test_places", [])),
                result=result,
                choices=tuple(entry["choices"]) if "choices" in entry else None,
                never_in_best=bool(entry.get("never_in_best", False)),
                never_in_rule_comparison=bool(entry.get("never_in_rule_comparison", False)),
                card_form=card_form,
                card_ms_est=card_ms_est,
                card_ms_basis=card_ms_basis,
            )
            self.rules[name] = spec

        self.presets: Dict[str, Dict[str, Any]] = copy.deepcopy(raw["presets"])
        for req_preset in ("F", "L12", "BEST"):
            if req_preset not in self.presets:
                raise ValueError(f"Missing required preset {req_preset!r} in {path}")
        # Validate every preset resolves cleanly & enforce never_in_best + Entry #23 card_form invariants
        # on BEST and on every derived preset whose 'inherits' chain reaches BEST
        for pname in self.presets:
            _, resolved_sw = self.resolve_preset(pname)
            if self._inherits_from_best(pname):
                for rname, rspec in self.rules.items():
                    if rspec.never_in_best and resolved_sw[rname] != rspec.off_value:
                        raise ValueError(
                            f"Rule {rname!r} has never_in_best=True and MUST remain {rspec.off_value!r} "
                            f"in preset {pname!r}!"
                        )
                    if (
                        rspec.station in CARD_FORM_REQUIRED_STATIONS
                        and (rspec.card_form is None or rspec.card_form == "not possible")
                        and resolved_sw[rname] != rspec.off_value
                    ):
                        raise ValueError(
                            f"Station {rspec.station} rule {rname!r} has card_form={rspec.card_form!r} "
                            f"and CANNOT enter preset {pname!r}!"
                        )

    def _inherits_from_best(self, preset_name: Optional[str]) -> bool:
        """Return True if `preset_name` is 'BEST' or its 'inherits' chain reaches 'BEST'."""
        cur = preset_name
        seen = set()
        while cur is not None:
            if cur == "BEST":
                return True
            if cur in seen:
                raise ValueError(f"Cyclic preset inheritance detected at {cur!r}")
            seen.add(cur)
            p = self.presets.get(cur)
            if not isinstance(p, dict):
                return False
            cur = p.get("inherits")
        return False

    def rules_for_station(self, station: int) -> List[RuleSpec]:
        if station not in VALID_STATIONS:
            raise ValueError(f"Invalid station {station}")
        return [r for r in self.rules.values() if r.station == station]

    def rule_station(self, name: str) -> int:
        if name not in self.rules:
            raise KeyError(f"Unknown setting switch: {name!r}")
        return self.rules[name].station

    def _coerce(self, spec: RuleSpec, val: Any) -> Any:
        if spec.type == "bool":
            if isinstance(val, bool):
                return val
            if isinstance(val, (int, float)):
                if val in (0, 1):
                    return bool(val)
                raise ValueError(f"Invalid numeric bool value {val!r} for switch {spec.name}; expected 0 or 1")
            s = str(val).strip().lower()
            if s in ("1", "true", "yes", "on"):
                return True
            if s in ("0", "false", "no", "off"):
                return False
            raise ValueError(f"Invalid bool value {val!r} for switch {spec.name}")
        if spec.type == "float":
            v = float(val)
            if not math.isfinite(v):
                raise ValueError(f"Non-finite value {val!r} is not allowed for switch {spec.name}")
            return v
        if spec.type == "enum":
            s = str(val).strip()
            if spec.choices and s not in spec.choices:
                raise ValueError(f"Invalid value {s!r} for {spec.name}; choices={spec.choices}")
            return s
        return val

    def validate_switches(
        self,
        switches: Dict[str, Any],
        *,
        rule_comparison: bool = False,
        allow_planned: bool = False,
        target_preset: Optional[str] = None,
    ) -> Dict[str, Any]:
        is_best_target = self._inherits_from_best(target_preset)
        out: Dict[str, Any] = {name: spec.default for name, spec in self.rules.items()}
        for k, v in switches.items():
            if k not in self.rules:
                raise KeyError(f"Unknown switch {k!r} not in settings.json")
            spec = self.rules[k]
            coerced = self._coerce(spec, v)
            if spec.state == "out" and coerced != spec.off_value:
                raise ValueError(
                    f"Switch {k!r} has state='out' (code removed from dj-base) and cannot be enabled! "
                    f"Recorded result: {spec.result}"
                )
            if is_best_target and spec.never_in_best and coerced != spec.off_value:
                raise ValueError(
                    f"Switch {k!r} has never_in_best=True and cannot be enabled on preset {target_preset!r}!"
                )
            if (
                is_best_target
                and spec.station in CARD_FORM_REQUIRED_STATIONS
                and (spec.card_form is None or spec.card_form == "not possible")
                and coerced != spec.off_value
            ):
                raise ValueError(
                    f"Switch {k!r} has card_form={spec.card_form!r} (Entry #23: may be tested, "
                    f"but cannot be enabled on preset {target_preset!r})!"
                )
            if rule_comparison and spec.never_in_rule_comparison and coerced != spec.off_value:
                raise ValueError(
                    f"Switch {k!r} is forbidden during rule comparisons / BEST sweeps (would hide faults)!"
                )
            if spec.state == "planned" and coerced != spec.off_value and not allow_planned:
                raise NotImplementedError(
                    f"Switch {k!r} has state='planned' (deferred until after 6b and options 2..5) "
                    f"and cannot be enabled yet."
                )
            out[k] = coerced
        return out

    def assert_allowed_for_comparison(self, switches: Dict[str, Any]) -> None:
        """Raise ValueError if any never_in_rule_comparison switch (e.g. fallback) is active."""
        for name, spec in self.rules.items():
            if spec.never_in_rule_comparison and switches.get(name, spec.off_value) != spec.off_value:
                raise ValueError(
                    f"Switch {name!r} cannot be active in rule comparisons or BEST ablations (hides faults)!"
                )

    def resolve_preset(
        self,
        preset_name: str,
        overrides: Optional[Dict[str, Any]] = None,
        *,
        rule_comparison: bool = False,
        _seen: Optional[set] = None,
    ) -> Tuple[str, Dict[str, Any]]:
        if preset_name not in self.presets:
            raise KeyError(f"Unknown preset {preset_name!r}; available={list(self.presets)}")
        seen = set() if _seen is None else _seen
        if preset_name in seen:
            raise ValueError(f"Cyclic preset inheritance detected at {preset_name!r}")
        seen = seen | {preset_name}
        p = self.presets[preset_name]
        engine = str(p["engine"])
        merged: Dict[str, Any] = {}
        if "inherits" in p:
            _, base_sw = self.resolve_preset(p["inherits"], _seen=seen)
            merged.update(base_sw)
        merged.update(p.get("switches", {}))
        if overrides:
            merged.update(overrides)
        validated = self.validate_switches(
            merged, rule_comparison=rule_comparison, target_preset=preset_name
        )
        return engine, validated

    def switches_up_to_station(self, switches: Dict[str, Any], max_station: int) -> Dict[str, Any]:
        """Return ONLY switches belonging to stations 1..max_station (canonical cache key input)."""
        if max_station not in VALID_STATIONS:
            raise ValueError(f"Invalid station {max_station}")
        return {
            name: switches[name]
            for name, spec in sorted(self.rules.items())
            if spec.station <= max_station
        }

    def switches_for_station(self, switches: Dict[str, Any], station: int) -> Dict[str, Any]:
        if station not in VALID_STATIONS:
            raise ValueError(f"Invalid station {station}")
        return {
            name: switches[name]
            for name, spec in sorted(self.rules.items())
            if spec.station == station
        }

    def ablation_configs_for_best(self) -> List[Tuple[str, int, Dict[str, Any]]]:
        """Return [(ablation_label, station_k, switches_dict), ...] turning every active BEST switch off once."""
        _, best_sw = self.resolve_preset("BEST")
        runs: List[Tuple[str, int, Dict[str, Any]]] = []
        for name, spec in self.rules.items():
            if spec.state == "out":
                continue
            if not spec.ablate_in_best:
                continue
            if best_sw[name] == spec.off_value:
                continue
            sw_copy = dict(best_sw)
            sw_copy[name] = spec.off_value
            runs.append((f"BEST_without_{name}", spec.station, self.validate_switches(sw_copy)))
        return runs


def parse_set_args(set_items: Optional[List[str]]) -> Dict[str, Any]:
    """Parse CLI --set key=value (or comma-separated k1=v1,k2=v2) into a raw override dict."""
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


_DEFAULT_REGISTRY: Optional[SettingsRegistry] = None


def load_registry(path: str = REGISTRY_PATH) -> SettingsRegistry:
    global _DEFAULT_REGISTRY
    if path == REGISTRY_PATH:
        if _DEFAULT_REGISTRY is None:
            _DEFAULT_REGISTRY = SettingsRegistry(path)
        return _DEFAULT_REGISTRY
    return SettingsRegistry(path)
