"""corp.py NAME [BASE=/tmp/c] : file lists.  project(name, base) -> incs, listed, allfiles"""
import pathlib, re, sys
R = {"uvm": [], "rvdv": ["rvdv/src", "rvdv/test", "rvdv/target/rv32imc", "rvdv/user_extension"], "cvv": ["cvv/lib/uvm_agents", "cvv/lib/uvm_libs", "cvv/lib/uvm_tests"], "axiavip": ["axiavip/src"],
     "otrtl": ["ot/hw/ip/%s/rtl" % x for x in "prim prim_generic tlul uart gpio i2c hmac aes spi_host spi_device rv_timer lc_ctrl entropy_src csrng edn keymgr kmac otbn otp_ctrl rom_ctrl sram_ctrl".split()] + ["ot/hw/top_earlgrey/rtl"],
     "otdv": ["ot/hw/dv/sv", "ot/hw/ip/prim/rtl", "ot/hw/ip/prim_generic/rtl", "ot/hw/ip/tlul/rtl", "ot/hw/top_earlgrey/rtl", "ot/hw/ip/uart/dv", "ot/hw/ip/uart/rtl", "ot/hw/ip/i2c/dv", "ot/hw/ip/i2c/rtl", "ot/hw/ip/gpio/dv", "ot/hw/ip/hmac/dv", "ot/hw/ip/hmac/rtl"],
     "ot": ["ot/hw"]}
def project(n, base="/tmp/c"):
    C = pathlib.Path(base); U = C/"uvm/src"
    fs = sorted({f for r in R[n] for f in (C/r).rglob("*") if f.suffix in (".sv", ".svh") and f.is_file()})
    incs = [U] + sorted({f.parent for f in fs})
    if n == "uvm": listed = []; fs = sorted(f for f in U.rglob("*.svh")); incs = [U]
    elif n.startswith("ot"): listed = [f for f in fs if f.suffix == ".sv" and (n != "otdv" or not ("/dv" in str(f) and not f.name.endswith(("_pkg.sv", "_if.sv"))))]
    else: listed = [f for f in fs if f.name.endswith(("_pkg.sv", "_if.sv", "_bfm.sv"))]
    if n in ("otrtl", "otdv"): listed = [f for f in listed if not re.match(r"chip_|earlgrey_pd|top_earlgrey\.sv|padring|physical_pads|clkgen|usr_access", f.name)]
    if n == "otrtl": return incs[1:], listed, fs
    return incs, [U/"uvm_pkg.sv"] + listed, fs
def filelist(n, base="/tmp/c"):
    i, l, _ = project(n, base); return "\n".join(["+incdir+%s" % x for x in i] + [str(x) for x in l]) + "\n"
if __name__ == "__main__": sys.stdout.write(filelist(*sys.argv[1:]))
