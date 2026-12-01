"""
Generates the RC32 + W5500 Ethernet hat KiCad project.

Run with KiCad's bundled Python:
  "%LOCALAPPDATA%/Programs/KiCad/10.0/bin/python.exe" hardware/scripts/build_hat.py

All coordinates below are "hat-local" millimetres, viewed from the TOP of the hat
(the side the W5500 module sits on):  x = across the board (0..23.82),
y = along the RC32, 0 = antenna end, increasing toward the USB-C end.
"""
import os, re, uuid, copy, json
import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ_DIR = os.path.normpath(os.path.join(HERE, "..", "rc32_w5500_hat"))
NAME = "rc32_w5500_hat"
FPLIB = "RC32_W5500_Hat"
KICAD_SHARE = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Programs", "KiCad", "10.0", "share", "kicad")
FP_DIR = os.path.join(KICAD_SHARE, "footprints")
SYM_DIR = os.path.join(KICAD_SHARE, "symbols")

OX, OY = 100.0, 100.0          # board placement offset on the KiCad canvas
BOARD_W = 23.82                # same width as the RC32
BOARD_L = 31.0                 # stops before the RC32's BOOT/RST buttons + USB-C

# ---------------------------------------------------------------- RC32 header geometry
# From the Heltec RC32-68 datasheet drawing: 2x10 @ 2.54, rows 20.12 apart (centred
# across the 23.82 width), header block centred 17.1 mm from the antenna end.
ROW_GAP = 20.12
HDR_CY = 17.1
J1_ORIGIN = (BOARD_W / 2, HDR_CY)
XL = BOARD_W / 2 - ROW_GAP / 2      # 1.85  (TOP view: pins 11..20)
XR = BOARD_W / 2 + ROW_GAP / 2      # 21.97 (TOP view: pins 10..1)
def hdr_y(k):                        # k = 0 at antenna end
    return HDR_CY - 4.5 * 2.54 + k * 2.54

RC32_PINS = {}   # pin -> (x, y)  hat-local, TOP view
for k in range(10):
    RC32_PINS[11 + k] = (XL, hdr_y(k))
    RC32_PINS[10 - k] = (XR, hdr_y(k))
RC32_NAMES = {1: "GND", 2: "VBAT", 3: "GND", 4: "5V", 5: "IO0", 6: "IO17", 7: "IO16", 8: "IO6",
              9: "IO5", 10: "IO4", 11: "IO44", 12: "IO43", 13: "IO42", 14: "IO41", 15: "IO40",
              16: "IO39", 17: "IO38", 18: "RST", 19: "3V3", 20: "GND"}

# ---------------------------------------------------------------- W5500 module geometry
# NXG-W5500-MOD: two 1x6 rows, 2.54 pitch, rows 20.32 apart, module 30 x 23.18 incl. RJ45.
# Mounted rotated so the RJ45 faces +x (overhangs the right side of the RC32).
MOD_ROW_GAP = 20.32
MOD_XS = 6.0                        # x of pins 6/12 (end away from the jack)
MOD_TOP_Y = 8.0                     # y of row with pins 1..6
J2_ORIGIN = (MOD_XS + 6.35, MOD_TOP_Y + MOD_ROW_GAP / 2)
MOD_PINS = {}
for i in range(6):
    MOD_PINS[1 + i] = (MOD_XS + 12.7 - 2.54 * i, MOD_TOP_Y)                 # GND GND MOSI SCLK nSS nINT
    MOD_PINS[7 + i] = (MOD_XS + 12.7 - 2.54 * i, MOD_TOP_Y + MOD_ROW_GAP)   # GND VIN VIN NC nRESET MISO
MOD_NAMES = {1: "GND", 2: "GND", 3: "MOSI", 4: "SCLK", 5: "nSS", 6: "nINT",
             7: "GND", 8: "VIN", 9: "VIN", 10: "NC", 11: "nRESET", 12: "MISO"}
MOD_JACK_FROM_PIN1 = 11.5           # pin1 row -> RJ45 front face (approx.)
MOD_BACK_FROM_PIN6 = 5.8
MOD_W = 23.18

# ---------------------------------------------------------------- netlist
NETS = {
    "GND":      [("J1", 1), ("J1", 3), ("J1", 20), ("J2", 1), ("J2", 2), ("J2", 7),
                 ("U1", 2), ("C1", 2), ("C3", 2)],          # C2 GND pad assigned later
    "+5V":      [("J1", 4), ("U1", 1), ("U1", 3), ("C1", 1)],
    "+3V3":     [("J1", 19), ("JP1", 1)],
    "LDO_3V3":  [("U1", 5), ("JP1", 3)],
    "ETH_3V3":  [("JP1", 2), ("J2", 8), ("J2", 9), ("C3", 1)],
    "ETH_CS":   [("J1", 13), ("J2", 5)],    # GPIO42
    "ETH_SCK":  [("J1", 14), ("J2", 4)],    # GPIO41
    "ETH_MOSI": [("J1", 15), ("J2", 3)],    # GPIO40
    "ETH_RST":  [("J1", 16), ("J2", 11)],   # GPIO39
    "ETH_MISO": [("J1", 17), ("J2", 12)],   # GPIO38
    "ETH_INT":  [("J1", 10), ("J2", 6)],    # GPIO4
}
NC_PINS = [("J1", p) for p in (2, 5, 6, 7, 8, 9, 11, 12, 18)] + [("J2", 10), ("U1", 4)]

# ---------------------------------------------------------------- parts
PARTS = {
  # ref: (lib, footprint, value, sym_lib_id, (x, y), rot)
  "J1":  (FPLIB, "RC32_Header_TopSide", "RC32 header (2x 1x10 male, pins down)",
          "Connector_Generic:Conn_01x20", J1_ORIGIN, 0),
  "J2":  (FPLIB, "W5500_Module_NXG", "NXG-W5500-MOD", "Connector_Generic:Conn_01x12", J2_ORIGIN, 0),
  "U1":  ("Package_TO_SOT_SMD", "SOT-23-5_HandSoldering", "AP2112K-3.3 (optional)",
          "Regulator_Linear:AP2112K-3.3", (13.6, 2.4), 180),
  "JP1": ("Jumper", "SolderJumper-3_P1.3mm_Open_RoundedPad1.0x1.5mm", "PWR SEL",
          "Jumper:SolderJumper_3_Open", (5.4, 1.8), 0),
  "C1":  ("Capacitor_SMD", "C_0805_2012Metric_Pad1.18x1.45mm_HandSolder", "1uF (optional)",
          "Device:C", (18.6, 1.8), 0),
  "C2":  ("Capacitor_SMD", "C_0805_2012Metric_Pad1.18x1.45mm_HandSolder", "1uF (optional)",
          "Device:C", (9.4, 2.4), 90),
  "C3":  ("Capacitor_SMD", "C_0805_2012Metric_Pad1.18x1.45mm_HandSolder", "10uF",
          "Device:C", (6.24, 4.6), 0),
}

def mm(v): return pcbnew.FromMM(v)
def P(x, y): return pcbnew.VECTOR2I(mm(OX + x), mm(OY + y))
def U(): return str(uuid.uuid4())

# ================================================================= custom footprints
def write_footprints():
    d = os.path.join(PROJ_DIR, FPLIB + ".pretty")
    os.makedirs(d, exist_ok=True)

    def txt(kind, val, x, y, layer, hide=False):
        h = ' (hide yes)' if hide else ''
        return (f'  (property "{kind}" "{val}" (at {x:.3f} {y:.3f} 0) (layer "{layer}"){h}\n'
                f'    (effects (font (size 0.8 0.8) (thickness 0.12))))\n')
    def line(x1, y1, x2, y2, layer, w=0.12):
        return f'  (fp_line (start {x1:.3f} {y1:.3f}) (end {x2:.3f} {y2:.3f}) (stroke (width {w}) (type solid)) (layer "{layer}"))\n'
    def rect(x1, y1, x2, y2, layer, w=0.1):
        return (line(x1, y1, x2, y1, layer, w) + line(x2, y1, x2, y2, layer, w) +
                line(x2, y2, x1, y2, layer, w) + line(x1, y2, x1, y1, layer, w))
    def pad(n, x, y, square=False):
        shape = "rect" if square else "circle"
        return (f'  (pad "{n}" thru_hole {shape} (at {x:.3f} {y:.3f}) (size 1.7 1.7) (drill 1.0) '
                f'(layers "*.Cu" "*.Mask"))\n')

    # --- RC32 header, as seen from the TOP of the RC32 (mirror of the Heltec pin map)
    ox, oy = J1_ORIGIN
    s = ('(footprint "RC32_Header_TopSide" (version 20240108) (generator "build_hat.py")\n'
         '  (layer "F.Cu")\n'
         '  (descr "Heltec RadioCore RC32 2x10 header, TOP-side view (pin map mirrored). Rows 20.12mm apart, 2.54mm pitch. Use 2x 1x10 male headers, pins pointing down into the RC32 top sockets.")\n'
         '  (attr through_hole)\n')
    s += txt("Reference", "REF**", 0, -13.2, "F.Fab")
    s += txt("Value", "RC32_Header_TopSide", 0, 13.2, "F.Fab")
    for p, (x, y) in RC32_PINS.items():
        s += pad(p, x - ox, y - oy, square=(p == 1))
    for xc in (XL - ox, XR - ox):
        s += rect(xc - 1.27, hdr_y(0) - oy - 1.27, xc + 1.27, hdr_y(9) - oy + 1.27, "F.Fab")
    s += ")\n"
    open(os.path.join(d, "RC32_Header_TopSide.kicad_mod"), "w").write(s)

    # --- W5500 module (rotated: RJ45 toward +x)
    ox, oy = J2_ORIGIN
    x_back = MOD_XS - MOD_BACK_FROM_PIN6 - ox
    x_jack = MOD_XS + 12.7 + MOD_JACK_FROM_PIN1 - ox
    y0, y1 = MOD_TOP_Y + MOD_ROW_GAP / 2 - MOD_W / 2 - oy, MOD_TOP_Y + MOD_ROW_GAP / 2 + MOD_W / 2 - oy
    s = ('(footprint "W5500_Module_NXG" (version 20240108) (generator "build_hat.py")\n'
         '  (layer "F.Cu")\n'
         '  (descr "NXG-W5500-MOD / WIZ850io-style W5500 module, 2x 1x6 @2.54, rows 20.32mm apart, RJ45 facing +X")\n'
         '  (attr through_hole)\n')
    s += txt("Reference", "REF**", 0, 0, "F.Fab")
    s += txt("Value", "W5500_Module_NXG", 0, 1.5, "F.Fab")
    for p, (x, y) in MOD_PINS.items():
        s += pad(p, x - ox, y - oy, square=(p == 1))
    s += rect(x_back, y0, x_jack, y1, "F.Fab")
    s += rect(x_jack - 21.3, oy - oy - 8.0, x_jack, 8.0, "F.Fab")     # RJ45 body (approx.)
    s += ")\n"
    open(os.path.join(d, "W5500_Module_NXG.kicad_mod"), "w").write(s)

    open(os.path.join(PROJ_DIR, "fp-lib-table"), "w").write(
        '(fp_lib_table\n  (version 7)\n'
        f'  (lib (name "{FPLIB}")(type "KiCad")(uri "${{KIPRJMOD}}/{FPLIB}.pretty")(options "")(descr "RC32 hat parts"))\n)\n')

# ================================================================= PCB
def build_pcb(sym_uuids):
    board = pcbnew.CreateEmptyBoard() if hasattr(pcbnew, "CreateEmptyBoard") else pcbnew.BOARD()
    ds = board.GetDesignSettings()
    ds.SetCopperLayerCount(2)

    nets = {}
    for n in list(NETS.keys()):
        ni = pcbnew.NETINFO_ITEM(board, "/" + n); board.Add(ni); nets[n] = ni
    pin_fn = {"J1": "Pin_{n}", "J2": "Pin_{n}", "U1": "NC"}
    for ref, num in NC_PINS:
        nm = f"unconnected-({ref}-{pin_fn[ref].format(n=num)}-Pad{num})"
        ni = pcbnew.NETINFO_ITEM(board, nm); board.Add(ni); nets[(ref, num)] = ni

    fps = {}
    for ref, (lib, fpname, val, _sym, (x, y), rot) in PARTS.items():
        libpath = os.path.join(PROJ_DIR, FPLIB + ".pretty") if lib == FPLIB else os.path.join(FP_DIR, lib + ".pretty")
        fp = pcbnew.FootprintLoad(libpath, fpname)
        fp.SetFPID(pcbnew.LIB_ID(lib, fpname))
        fp.SetReference(ref); fp.SetValue(val)
        fp.SetPosition(P(x, y)); fp.SetOrientationDegrees(rot)
        fp.SetPath(pcbnew.KIID_PATH("/" + sym_uuids[ref]))
        board.Add(fp); fps[ref] = fp

    def pad(ref, num):
        for p in fps[ref].Pads():
            if p.GetNumber() == str(num): return p
        raise KeyError((ref, num))
    def padpos(ref, num):
        v = pad(ref, num).GetPosition(); return (pcbnew.ToMM(v.x) - OX, pcbnew.ToMM(v.y) - OY)

    # C2: top pad -> LDO_3V3, bottom pad -> GND
    c2 = sorted([("1", padpos("C2", 1)[1]), ("2", padpos("C2", 2)[1])], key=lambda t: t[1])
    NETS["LDO_3V3"].append(("C2", int(c2[0][0]))); NETS["GND"].append(("C2", int(c2[1][0])))
    for n, members in NETS.items():
        for ref, num in members: pad(ref, num).SetNet(nets[n])
    for ref, num in NC_PINS: pad(ref, num).SetNet(nets[(ref, num)])
    # reference designators: U1 inside its body, the rest on the fab layer (see assembly PDF)
    for ref, fp in fps.items():
        r = fp.Reference()
        if ref == "U1":
            r.SetPosition(P(13.6, 2.4)); r.SetTextAngleDegrees(90)
            r.SetTextSize(pcbnew.VECTOR2I(mm(0.8), mm(0.8))); r.SetTextThickness(mm(0.12))
        else:
            r.SetLayer(pcbnew.F_Fab)

    # sanity: custom footprint pads land where the routing below expects
    for p, xy in RC32_PINS.items():
        assert max(abs(a - b) for a, b in zip(padpos("J1", p), xy)) < 1e-3, p
    for p, xy in MOD_PINS.items():
        assert max(abs(a - b) for a, b in zip(padpos("J2", p), xy)) < 1e-3, p

    # ---- board outline: RC32 width, R3 corners at antenna end, R1 at the other end
    def seg(a, b, layer=pcbnew.Edge_Cuts, w=0.1):
        s = pcbnew.PCB_SHAPE(board); s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(P(*a)); s.SetEnd(P(*b)); s.SetLayer(layer); s.SetWidth(mm(w)); board.Add(s)
    def arc(a, m, b, layer=pcbnew.Edge_Cuts, w=0.1):
        s = pcbnew.PCB_SHAPE(board); s.SetShape(pcbnew.SHAPE_T_ARC)
        s.SetArcGeometry(P(*a), P(*m), P(*b)); s.SetLayer(layer); s.SetWidth(mm(w)); board.Add(s)
    W, L, R1, R2 = BOARD_W, BOARD_L, 3.0, 1.0
    import math
    k = 1 - 1 / math.sqrt(2)
    seg((R1, 0), (W - R1, 0));            arc((W - R1, 0), (W - R1 * k, R1 * k), (W, R1))
    seg((W, R1), (W, L - R2));            arc((W, L - R2), (W - R2 * k, L - R2 * k), (W - R2, L))
    seg((W - R2, L), (R2, L));            arc((R2, L), (R2 * k, L - R2 * k), (0, L - R2))
    seg((0, L - R2), (0, R1));            arc((0, R1), (R1 * k, R1 * k), (R1, 0))

    # ---- routing
    def track(pts, net, w, layer=pcbnew.F_Cu):
        for a, b in zip(pts, pts[1:]):
            t = pcbnew.PCB_TRACK(board); t.SetStart(P(*a)); t.SetEnd(P(*b))
            t.SetWidth(mm(w)); t.SetLayer(layer); t.SetNet(nets[net]); board.Add(t)
    def via(xy, net):
        v = pcbnew.PCB_VIA(board); v.SetPosition(P(*xy)); v.SetDrill(mm(0.3))
        try: v.SetWidth(mm(0.6))
        except TypeError: v.SetWidth(pcbnew.F_Cu, mm(0.6))
        v.SetNet(nets[net]); board.Add(v)
    F, B = pcbnew.F_Cu, pcbnew.B_Cu
    J1, J2 = RC32_PINS, MOD_PINS
    SIG, PWR = 0.25, 0.4

    # SPI + control, all on top copper
    track([J2[5], (J2[5][0], J1[13][1]), J1[13]], "ETH_CS", SIG)
    track([J2[4], (J2[4][0], J1[14][1]), J1[14]], "ETH_SCK", SIG)
    track([J2[3], (J2[3][0], J1[15][1]), J1[15]], "ETH_MOSI", SIG)
    track([J2[11], (J2[11][0], J1[16][1]), J1[16]], "ETH_RST", SIG)
    track([J2[12], (J2[12][0], J1[17][1]), J1[17]], "ETH_MISO", SIG)
    track([J2[6], (J2[6][0], 6.55), (21.0, 6.55), J1[10]], "ETH_INT", SIG)

    # +3V3 from RC32 pin 19 -> JP1 pad 1 (bottom copper up the left channel)
    jp1 = padpos("JP1", 1); via((3.6, 3.4), "+3V3")
    track([(3.6, 3.4), jp1], "+3V3", PWR, F)
    track([J1[19], (3.6, 24.8), (3.6, 3.4)], "+3V3", PWR, B)
    # ETH_3V3: JP1 pad 2 -> C3 -> via -> bottom copper down the middle -> module VIN pins 8 & 9
    jp2 = padpos("JP1", 2); c3 = padpos("C3", 1)
    track([jp2, (jp2[0], 3.2), c3], "ETH_3V3", PWR, F)
    via((jp2[0], 3.2), "ETH_3V3")
    track([(jp2[0], 3.2), (14.9, 3.2), (14.9, J2[9][1])], "ETH_3V3", 0.3, B)
    track([J2[9], J2[8]], "ETH_3V3", 0.3, B)
    # LDO_3V3: U1 VOUT -> C2 (top pad) -> JP1 pad 3
    u5 = padpos("U1", 5); c2t = padpos("C2", int(c2[0][0])); jp3 = padpos("JP1", 3)
    track([u5, (10.6, u5[1]), (10.6, c2t[1]), c2t, (7.2, c2t[1]), jp3], "LDO_3V3", PWR, F)
    # +5V: RC32 pin 4 -> right channel (bottom) -> via -> C1 + U1 VIN/EN
    u1, u3, c1 = padpos("U1", 1), padpos("U1", 3), padpos("C1", 1)
    track([u3, (16.15, u3[1]), (16.15, u1[1]), u1], "+5V", PWR, F)
    track([(16.15, c1[1]), c1, (c1[0], 3.4)], "+5V", PWR, F)
    via((c1[0], 3.4), "+5V")
    track([(c1[0], 3.4), (20.33, 3.4), (20.33, 20.0), J1[4]], "+5V", PWR, B)

    u2 = padpos("U1", 2)
    track([u2, (13.4, u2[1])], "GND", PWR, F); via((13.4, u2[1]), "GND")
    # GND stitching
    for xy in [(17.5, 12.0), (17.5, 24.0), (11.5, 20.0), (11.5, 17.0), (11.5, 25.5),
               (5.0, 14.56), (8.4, 5.6), (12.0, 5.2), (17.5, 17.0)]:
        via(xy, "GND")

    # ---- GND pours, both layers
    for layer in (F, B):
        z = pcbnew.ZONE(board); z.SetLayer(layer); z.SetNetCode(nets["GND"].GetNetCode())
        ol = z.Outline(); ol.NewOutline()
        for x, y in [(-1, -1), (W + 1, -1), (W + 1, L + 1), (-1, L + 1)]:
            ol.Append(mm(OX + x), mm(OY + y))
        try: z.SetLocalClearance(mm(0.3))
        except Exception: z.SetZoneClearance(mm(0.3))
        z.SetMinThickness(mm(0.25))
        z.SetPadConnection(pcbnew.ZONE_CONNECTION_THERMAL)
        z.SetThermalReliefGap(mm(0.4)); z.SetThermalReliefSpokeWidth(mm(0.4))
        z.SetZoneName("GND_" + ("F" if layer == F else "B"))
        board.Add(z)

    # ---- silkscreen
    def text(s, x, y, size=0.8, layer=pcbnew.F_SilkS, just="L", rot=0):
        t = pcbnew.PCB_TEXT(board); t.SetText(s); t.SetPosition(P(x, y)); t.SetLayer(layer)
        t.SetTextSize(pcbnew.VECTOR2I(mm(size), mm(size))); t.SetTextThickness(mm(size * 0.15))
        t.SetHorizJustify({"L": pcbnew.GR_TEXT_H_ALIGN_LEFT, "R": pcbnew.GR_TEXT_H_ALIGN_RIGHT,
                           "C": pcbnew.GR_TEXT_H_ALIGN_CENTER}[just])
        if rot: t.SetTextAngleDegrees(rot)
        if layer == pcbnew.B_SilkS: t.SetMirrored(True)
        board.Add(t)
    left = {11: "44", 12: "43", 13: "42 CS", 14: "41 SCK", 15: "40 MOSI", 16: "39 RST",
            17: "38 MISO", 18: "RST", 19: "3V3", 20: "G"}
    right = {10: "INT 4", 9: "5", 8: "6", 7: "16", 6: "17", 5: "0", 4: "5V", 3: "GND", 2: "VBAT", 1: "G"}
    for p, s in left.items():  text(s, XL + 1.05, RC32_PINS[p][1])
    for p, s in right.items(): text(s, XR - 1.05, RC32_PINS[p][1], just="R")
    # module outline on silk (inside the board only) + jack direction
    yt, yb = MOD_TOP_Y + MOD_ROW_GAP / 2 - MOD_W / 2, MOD_TOP_Y + MOD_ROW_GAP / 2 + MOD_W / 2
    xb = MOD_XS - MOD_BACK_FROM_PIN6
    yt = yt + 0.2
    for a, b in [((3.0, yt), (20.8, yt)), ((xb, yb), (W - 0.6, yb)), ((xb, 7.0), (xb, yb))]:
        seg(a, b, pcbnew.F_SilkS, 0.12)
    text("W5500 MODULE", 14.0, 22.3, 0.8, just="C")
    text("RJ45 →", 14.0, 24.2, 0.8, just="C")
    text("1", MOD_PINS[1][0] + 1.3, MOD_PINS[1][1] + 1.25, 0.8, just="C")
    # bottom-side notes
    BS = pcbnew.B_SilkS
    notes = ["RC32 W5500 HAT v1.0", "^ ANTENNA END ^", "", "JP1 power select:",
             "1-2 = RC32 3V3 (default)", "2-3 = LDO from 5V", "",
             "CS=42 SCK=41 MOSI=40", "MISO=38 RST=39 INT=4"]
    for i, s in enumerate(notes):
        text(s, BOARD_W / 2, 10.3 + i * 1.45, 0.8, BS, "C")

    # ---- save, fill zones
    pcb_path = os.path.join(PROJ_DIR, NAME + ".kicad_pcb")
    board.SetFileName(pcb_path)
    pcbnew.ZONE_FILLER(board).Fill(board.Zones())
    board.Save(pcb_path)
    return {ref: fp for ref, fp in fps.items()}

# ================================================================= schematic
def sexp_parse(s):
    toks = re.findall(r'"(?:\\.|[^"\\])*"|\(|\)|[^\s()"]+', s)
    stack = [[]]
    for t in toks:
        if t == "(": stack.append([])
        elif t == ")": x = stack.pop(); stack[-1].append(x)
        else: stack[-1].append(t)
    return stack[0][0]
def sexp_str(x, ind=0):
    if not isinstance(x, list): return x
    if all(not isinstance(e, list) for e in x):
        return "(" + " ".join(x) + ")"
    out = "(" + " ".join(e for e in x if not isinstance(e, list) and x.index(e) < 2 or False)
    head = []
    rest = []
    seen_list = False
    for e in x:
        if isinstance(e, list): seen_list = True
        (rest if seen_list else head).append(e)
    out = "(" + " ".join(head)
    for e in rest:
        out += "\n" + "\t" * (ind + 1) + sexp_str(e, ind + 1)
    return out + "\n" + "\t" * ind + ")"

_libcache = {}
def lib_symbol(lib_id):
    lib, name = lib_id.split(":")
    if lib not in _libcache:
        _libcache[lib] = sexp_parse(open(os.path.join(SYM_DIR, lib + ".kicad_sym"), encoding="utf-8").read())
    root = _libcache[lib]
    syms = {e[1].strip('"'): e for e in root if isinstance(e, list) and e[0] == "symbol"}
    node = copy.deepcopy(syms[name])
    ext = [e for e in node if isinstance(e, list) and e[0] == "extends"]
    if ext:
        parent = copy.deepcopy(syms[ext[0][1].strip('"')])
        pname = ext[0][1].strip('"')
        props = [e for e in node if isinstance(e, list) and e[0] == "property"]
        flat = [parent[0], parent[1]]
        for e in parent[2:]:
            if isinstance(e, list) and e[0] == "property": continue
            if isinstance(e, list) and e[0] == "symbol":
                e[1] = e[1].replace(pname, name)
            flat.append(e)
        # put properties right after header items
        idx = next(i for i, e in enumerate(flat) if isinstance(e, list) and e[0] == "symbol")
        node = flat[:idx] + props + flat[idx:]
    node[1] = f'"{lib}:{name}"'
    return node

def sym_pins(node):
    pins = {}
    def walk(n):
        for e in n:
            if isinstance(e, list):
                if e[0] == "pin":
                    at = next(a for a in e if isinstance(a, list) and a[0] == "at")
                    num = next(a for a in e if isinstance(a, list) and a[0] == "number")[1].strip('"')
                    pins[num] = (float(at[1]), float(at[2]), float(at[3]) if len(at) > 3 else 0.0)
                else: walk(e)
    walk(node); return pins

def build_sch(sym_uuids):
    root_uuid = sym_uuids["__root__"]
    placements = {"J1": (60.96, 101.6), "J2": (210.82, 101.6), "U1": (124.46, 63.5),
                  "JP1": (167.64, 63.5), "C1": (101.6, 66.04), "C2": (142.24, 66.04),
                  "C3": (190.5, 66.04), "#FLG01": (88.9, 40.64), "#FLG02": (88.9, 48.26)}
    libs, out = {}, []
    net_of = {}
    for n, mem in NETS.items():
        for m in mem: net_of[m] = n

    def prop(k, v, x, y, hide=False, size=1.27):
        h = " (hide yes)" if hide else ""
        return f'\t\t(property "{k}" "{v}" (at {x:.2f} {y:.2f} 0) (effects (font (size {size} {size})){h}))\n'

    items = list(PARTS.items()) + [("#FLG01", (None, None, "PWR_FLAG", "power:PWR_FLAG", None, 0)),
                                   ("#FLG02", (None, None, "PWR_FLAG", "power:PWR_FLAG", None, 0))]
    flag_nets = {"#FLG01": "+5V", "#FLG02": "GND"}
    for ref, (lib, fpname, val, lib_id, _xy, _rot) in items:
        if lib_id not in libs: libs[lib_id] = lib_symbol(lib_id)
        X, Y = placements[ref]
        pins = sym_pins(libs[lib_id])
        fpfield = f"{lib}:{fpname}" if lib else ""
        u = sym_uuids.setdefault(ref, U())
        s = (f'\t(symbol (lib_id "{lib_id}") (at {X:.2f} {Y:.2f} 0) (unit 1)\n'
             f'\t\t(exclude_from_sim no) (in_bom {"no" if ref.startswith("#") or ref == "JP1" else "yes"}) (on_board {"no" if ref.startswith("#") else "yes"}) (dnp no)\n'
             f'\t\t(uuid "{u}")\n')
        s += prop("Reference", ref, X + 2.54, Y - 3.0 - (25 if ref == "J1" else 15 if ref == "J2" else 0), hide=ref.startswith("#"))
        s += prop("Value", val, X + 2.54, Y + 3.0 + (25 if ref == "J1" else 15 if ref == "J2" else 0))
        s += prop("Footprint", fpfield, X, Y, hide=True)
        s += prop("Datasheet", "", X, Y, hide=True)
        for num in pins: s += f'\t\t(pin "{num}" (uuid "{U()}"))\n'
        s += (f'\t\t(instances (project "{NAME}" (path "/{root_uuid}" (reference "{ref}") (unit 1))))\n\t)\n')
        out.append(s)
        # labels / no-connects on every pin
        for num, (px, py, ang) in pins.items():
            cx, cy = round(X + px, 2), round(Y - py, 2)
            key = (ref, int(num)) if num.isdigit() else (ref, num)
            if ref in flag_nets: net = flag_nets[ref]
            else: net = net_of.get(key)
            if net is None:
                out.append(f'\t(no_connect (at {cx:.2f} {cy:.2f}) (uuid "{U()}"))\n')
                continue
            la = (int(ang) + 180) % 360
            just = {0: "left", 90: "left", 180: "right", 270: "right"}[la]
            out.append(f'\t(label "{net}" (at {cx:.2f} {cy:.2f} {la}) (fields_autoplaced yes)\n'
                       f'\t\t(effects (font (size 1.27 1.27)) (justify {just} bottom)) (uuid "{U()}"))\n')

    # pin-name annotation text next to the generic connectors
    notes = []
    p1 = sym_pins(libs["Connector_Generic:Conn_01x20"])
    for num, (px, py, _a) in p1.items():
        n = int(num)
        notes.append(f'\t(text "{n}: {RC32_NAMES[n]}" (exclude_from_sim no) (at {60.96 + 3.0:.2f} {101.6 - py + 0.6:.2f} 0)\n'
                     f'\t\t(effects (font (size 1.0 1.0)) (justify left bottom)) (uuid "{U()}"))\n')
    p2 = sym_pins(libs["Connector_Generic:Conn_01x12"])
    for num, (px, py, _a) in p2.items():
        n = int(num)
        notes.append(f'\t(text "{n}: {MOD_NAMES[n]}" (exclude_from_sim no) (at {210.82 + 3.0:.2f} {101.6 - py + 0.6:.2f} 0)\n'
                     f'\t\t(effects (font (size 1.0 1.0)) (justify left bottom)) (uuid "{U()}"))\n')
    general = [
        "RC32 (Heltec RadioCore RC32-68, ESP32-S3R8 + MM6108Q HaLow) -> W5500 Ethernet hat",
        "J1 connects to the TOP of the RC32 (pin numbers = Heltec pin numbers).",
        "HaLow module uses GPIO1,3,8,9,10,11,12,13,14 internally - not used here.",
        "W5500 on SPI3 (GPIO matrix): CS=42 SCK=41 MOSI=40 MISO=38 RST=39 INT=4",
        "JP1: bridge 1-2 = power W5500 from RC32 3V3 (default, U1/C1/C2 not fitted)",
        "     bridge 2-3 = power W5500 from U1 LDO fed by RC32 5V (USB powered only)",
    ]
    for i, g in enumerate(general):
        notes.append(f'\t(text "{g}" (exclude_from_sim no) (at 30.48 {152.4 + i * 3.0:.2f} 0)\n'
                     f'\t\t(effects (font (size 1.4 1.4)) (justify left bottom)) (uuid "{U()}"))\n')

    libtxt = "\t(lib_symbols\n" + "".join("\t\t" + sexp_str(v, 2) + "\n" for v in libs.values()) + "\t)\n"
    sch = (f'(kicad_sch (version 20250114) (generator "eeschema") (generator_version "9.0")\n'
           f'\t(uuid "{root_uuid}")\n\t(paper "A4")\n'
           f'\t(title_block (title "RC32 W5500 Ethernet Hat") (rev "1.0") (comment 1 "Hand-solder build; J1 = top side of RC32"))\n'
           + libtxt + "".join(out) + "".join(notes) +
           f'\t(sheet_instances (path "/" (page "1")))\n\t(embedded_fonts no)\n)\n')
    open(os.path.join(PROJ_DIR, NAME + ".kicad_sch"), "w", encoding="utf-8").write(sch)

def write_project():
    pro = {
        "board": {"design_settings": {"rules": {"min_clearance": 0.2, "min_track_width": 0.2,
                                                "min_via_diameter": 0.5, "min_through_hole_diameter": 0.3,
                                                "min_copper_edge_clearance": 0.3}}},
        "meta": {"filename": NAME + ".kicad_pro", "version": 3},
        "net_settings": {"classes": [{"name": "Default", "clearance": 0.2, "track_width": 0.25,
                                      "via_diameter": 0.6, "via_drill": 0.3}], "meta": {"version": 4}},
    }
    json.dump(pro, open(os.path.join(PROJ_DIR, NAME + ".kicad_pro"), "w"), indent=2)

if __name__ == "__main__":
    os.makedirs(PROJ_DIR, exist_ok=True)
    sym_uuids = {"__root__": U()}
    for r in PARTS: sym_uuids[r] = U()
    write_project()
    write_footprints()
    build_pcb(sym_uuids)
    build_sch(sym_uuids)
    print("ok ->", PROJ_DIR)
