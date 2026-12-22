"""otlist.py UVMSRC OTROOT -> args 'incs -- files' one per line"""
import pathlib, sys
uvm, ot = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
dirs = ["hw/dv/sv", "hw/ip/prim/rtl", "hw/ip/tlul", "hw/ip/uart", "hw/ip/i2c", "hw/ip/hmac", "hw/ip/spi_host"]
skip = ("/tests/", "generic_dv", "tl_agent/dv", "/tb/", "/sva/", "/cov/", "pre_dv", "crypto_dpi", "/lint/", "/fpv/")
fs = sorted({f for d in dirs for f in (ot/d).rglob("*.sv*") if not any(s in f.as_posix() for s in skip)})
print("\n".join([uvm.as_posix()] + sorted({f.parent.as_posix() for f in fs})))
print("--"); print((uvm/"uvm_pkg.sv").as_posix())
for f in fs:
    if f.name.endswith("_pkg.sv") or f.name.endswith("_if.sv"): print(f.as_posix())
