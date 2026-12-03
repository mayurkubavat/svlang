#!/usr/bin/env python3
"""Small EDA Tool Example (~68 LOC): Zero-Copy Python/PyArrow UPF Power-Crossing Auditor.

Consumes only the frozen C11 ABI via `svlang_sdk` + PyArrow C Data Interface (zero buffer copies).
"""
from __future__ import annotations

import json
import sys
import pyarrow as pa
from svlang_sdk import Durability, Host

SV_RTL = """
module u_timer(input logic pclk, output logic tim_irq);
  assign tim_irq = pclk;
endmodule
module soc_pmu_timer(input logic pclk, output logic irq_out);
  wire tim_irq_net;
  u_timer u_tim(.pclk(pclk), .tim_irq(tim_irq_net));
  assign irq_out = tim_irq_net;
endmodule
"""

UPF_INTENT = """
create_power_domain PD_AON -include_scope
create_power_domain PD_TIM -elements {u_tim}
"""


def main() -> int:
    with Host() as host:
        host.set_file("rtl/soc_pmu_timer.sv", SV_RTL, Durability.LOW)
        host.set_file("power/soc.upf", UPF_INTENT, Durability.LOW)
        with host.take_snapshot() as snap:
            with snap.build_graph("soc_pmu_timer") as graph:
                # 1. Zero-copy columnar export via Apache Arrow C Data Interface
                arrow_tbl = graph.entities_arrow()
                pa_arr = pa.array(arrow_tbl)  # invokes __arrow_c_array__ PyCapsule
                names = pa_arr.field("name").to_pylist()
                kinds = pa_arr.field("kind").to_pylist()
                ids = pa_arr.field("entity_id").to_pylist()

                # 2. Apply interactive what-if overlay on tim_irq_net without mutating RTL
                id_by_name = dict(zip(names, ids))
                tim_id = id_by_name.get("tim_irq_net")
                irq_id = id_by_name.get("irq_out")
                assert tim_id is not None and irq_id is not None
                graph.apply_overlay_str(tim_id, "what_if_sleep", "upf.power_domain", "domain", "PD_OFF")
                graph.apply_overlay_str(irq_id, "soc.upf", "upf.power_domain", "domain", "PD_AON")

                # 3. Query provenance & crossings
                prov = graph.explain_overlay(tim_id, "upf.power_domain", "domain")
                crossings = graph.power_crossings()
                print(
                    json.dumps(
                        {
                            "arrow_rows": len(pa_arr),
                            "kinds": sorted(set(kinds)),
                            "winner_domain": prov.get("winner", {}).get("value"),
                            "crossings_checked": len(crossings.get("crossings", [])),
                        }
                    )
                )
    return 0


if __name__ == "__main__":
    sys.exit(main())
