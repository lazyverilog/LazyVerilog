#!/usr/bin/env bash
# Compare the wires `:Diagram` draws with slang's elaboration, on real designs.
#
#   scripts/check-diagram-corpora.sh <lazyverilog-diagram-check> [ibex cv32e40p ...]
#
# The corpora are the pinned ones of scripts/fetch-corpora.sh; one that is not
# fetched is an error, so that nothing is skipped unseen.
set -uo pipefail
cd "$(dirname "$0")/.."
check=$1; shift
[ $# -gt 0 ] || set -- ibex cv32e40p
lists=$(mktemp -d)
trap 'rm -rf "$lists"' EXIT
rtl=$PWD/tests/rtl
if command -v cygpath >/dev/null; then rtl=$(cygpath -m "$rtl"); fi

files() { find "$@" -name '*.sv' -o -name '*.v' | sort; }

list_ibex() {
    local ip=$rtl/ibex/vendor/lowrisc_ip
    echo "+incdir+$ip/ip/prim/rtl"
    echo "+incdir+$ip/dv/sv/dv_utils"
    echo "+incdir+$rtl/ibex/rtl"
    files "$rtl/ibex/rtl" "$ip/ip/prim_generic/rtl" "$ip/ip/prim/rtl"
}
list_cv32e40p() {
    echo "+incdir+$rtl/cv32e40p/rtl/include"
    files "$rtl/cv32e40p/rtl" "$rtl/cv32e40p/bhv/cv32e40p_sim_clock_gate.sv"
}
list_cva6() {
    echo "+incdir+$rtl/cva6/core/include"
    echo "+incdir+$rtl/cva6/vendor/pulp-platform/common_cells/include"
    echo "+incdir+$rtl/cva6/vendor/pulp-platform/axi/include"
    ls "$rtl"/cva6/core/include/{config_pkg,cv64a6_imafdc_sv39_config_pkg,riscv_pkg,ariane_pkg,build_config_pkg,std_cache_pkg,wt_cache_pkg,instr_tracer_pkg,cvxif_compressed_instr_pkg}.sv 2>/dev/null
    files "$rtl"/cva6/core/*.sv "$rtl/cva6/core/frontend" "$rtl/cva6/core/cache_subsystem" \
        "$rtl/cva6/core/pmp/src" "$rtl/cva6/core/cva6_mmu" \
        "$rtl/cva6/vendor/pulp-platform/common_cells/src" \
        "$rtl/cva6/vendor/pulp-platform/axi/src" \
        "$rtl/cva6/vendor/pulp-platform/fpga-support/rtl"
}
list_opentitan() {
    local hw=$rtl/opentitan/hw
    echo "+incdir+$hw/ip/prim/rtl"
    echo "+incdir+$hw/dv/sv/dv_utils"
    files "$hw"/ip/*/rtl "$hw/ip/prim_generic/rtl" "$hw/top_earlgrey/rtl" \
        "$hw"/top_earlgrey/ip_autogen/*/rtl "$hw"/top_earlgrey/ip/*/rtl
}

status=0
for name in "$@"; do
    [ -e "$rtl/$name/.git" ] || { echo "error: fetch $name first (scripts/fetch-corpora.sh)" >&2; exit 2; }
    "list_$name" > "$lists/$name.f"
    echo "== $name"
    "$check" -f "$lists/$name.f" "$rtl/$name" || status=1
done
exit $status
