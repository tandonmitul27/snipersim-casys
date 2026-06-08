"""
banked_rob_model.py -- general CACTI-7 banked-ROB model (per core).

At high clock a monolithic, multi-ported ROB cannot meet the cycle budget, so
McPAT (-opt_for_clk 1) falls back to a latency-pushed array whose area/power
explode. Real high-frequency ROBs are banked + pipelined. We model one core's
ROB in CACTI-7 (22 nm) as `nbanks` banks, ports per bank = ceil(pipeline width /
nbanks). The area/read-energy/write-energy/leakage were characterised in CACTI-7
at representative ROB sizes (the table below) and are interpolated for arbitrary
sizes; the dominant variable (ROB entries) is fully general.

Generality:
  * ROB size  -> piecewise-linear interpolation of the CACTI table (any size).
  * frequency -> enters ONLY through runtime power = energy * accesses / time
                 (energy/area/leakage are frequency-independent). A meets-timing
                 check flags clocks faster than the per-bank CACTI latency allows.
  * pipeline width / ports -> read = commit width, write = peak issue width,
                 taken from the config; area/energy are scaled first-order from the
                 calibrated 8R/8W baseline by the port ratio (a documented
                 approximation -- regenerate the table with CACTI for large width
                 changes).

CACTI table: 4 banks x 2R+2W (= 8R+8W aggregate), 8 B/entry, 22 nm.
reproduce: cacti -infile <cfg: -size entries*8, -UCA banks 4, -exclusive R/W ports 2>.
"""
import math

# total ROB entries -> per-core CACTI-7 metrics (4 banks x 2R+2W, 8 B/entry, 22 nm)
TABLE = {
    128:  dict(read_nJ=0.00300793, write_nJ=0.00314652,
              leak_W=(4*0.426469 + 0.20935)/1000.0,  area_mm2=0.0170545, cycle_ns=0.0614356),
    256:  dict(read_nJ=0.00341009, write_nJ=0.00376059,
              leak_W=(4*0.640645 + 0.247415)/1000.0, area_mm2=0.0227201, cycle_ns=0.0707881),
    512:  dict(read_nJ=0.00418136, write_nJ=0.00495567,
              leak_W=(4*1.05724 + 0.320171)/1000.0,  area_mm2=0.0337635, cycle_ns=0.0906574),
    1024: dict(read_nJ=0.00605284, write_nJ=0.00666493,
              leak_W=(4*1.73821 + 0.403128)/1000.0,  area_mm2=0.0582798, cycle_ns=0.112386),
}
CALIB_BANKS = 4
CALIB_RD_PORTS = 8   # aggregate read ports the table was generated with
CALIB_WR_PORTS = 8   # aggregate write ports the table was generated with
BANK_DEPTH_MAX = 256  # keep per-bank depth small enough to stay single-cycle


def _interp(entries, field):
    keys = sorted(TABLE)
    if entries in TABLE:
        return TABLE[entries][field]
    if entries <= keys[0]:
        a, b = keys[0], keys[1]
    elif entries >= keys[-1]:
        a, b = keys[-2], keys[-1]
    else:
        b = next(k for k in keys if k > entries)
        a = max(k for k in keys if k < entries)
    ya, yb = TABLE[a][field], TABLE[b][field]
    return ya + (yb - ya) * (entries - a) / float(b - a)


def nbanks_for(entries):
    """Bank count so each bank stays <= BANK_DEPTH_MAX entries (>= calibrated 4)."""
    n = CALIB_BANKS
    while entries / n > BANK_DEPTH_MAX and n < 64:
        n *= 2
    return n


def banked_rob(entries, rd_ports=CALIB_RD_PORTS, wr_ports=CALIB_WR_PORTS):
    """Per-core banked ROB metrics for `entries` entries and the given aggregate
    read/write port counts. Returns area (mm^2), read/write energy (nJ/access),
    leakage (W), per-bank cycle time (ns), and bank count."""
    entries = max(1, int(entries))
    rd = _interp(entries, 'read_nJ')
    wr = _interp(entries, 'write_nJ')
    area = _interp(entries, 'area_mm2')
    leak = _interp(entries, 'leak_W')
    cyc = _interp(entries, 'cycle_ns')
    # first-order scaling from the calibrated 8R/8W baseline
    rd *= rd_ports / float(CALIB_RD_PORTS)
    wr *= wr_ports / float(CALIB_WR_PORTS)
    port_ratio = (rd_ports + wr_ports) / float(CALIB_RD_PORTS + CALIB_WR_PORTS)
    area *= port_ratio
    leak *= port_ratio
    return dict(area_mm2=area, read_nJ=rd, write_nJ=wr, leak_W=leak,
                cycle_ns=cyc, nbanks=nbanks_for(entries))


def meets_timing(entries, freq_ghz):
    """True if the per-bank CACTI latency fits the cycle budget at freq_ghz."""
    return _interp(entries, 'cycle_ns') <= (1.0 / freq_ghz)
