"""list.py NAME -> incs, --, project files, ++, files to open (one per line)"""
import pathlib, sys
C = pathlib.Path("/tmp/c"); n = sys.argv[1]; U = C/"uvm/src"
roots = {"uvm": [], "rvdv": ["rvdv/src", "rvdv/test", "rvdv/target/rv32imc", "rvdv/user_extension"], "cvv": ["cvv/lib/uvm_agents", "cvv/lib/uvm_libs", "cvv/lib/uvm_tests"], "axiavip": ["axiavip/src"], **{"h%d" % k: ["h%d" % k] for k in range(1, 6)}, "tvip": ["tue/src", "tvipc/src", "tvip/src"]}[n]
fs = sorted({f for r in roots for f in (C/r).rglob("*") if f.suffix in (".sv", ".svh") and f.is_file()})
incs = [U] + sorted({f.parent for f in fs})
pk = [f for f in fs if f.name.endswith("_pkg.sv") or f.name.endswith("_if.sv") or f.name.endswith("_bfm.sv")]
if n == "uvm": fs = sorted(f for f in U.rglob("*.svh"))
print(*incs, "--", U/"uvm_pkg.sv", *pk, "++", *([f for f in fs if f not in ()]), sep="\n")
