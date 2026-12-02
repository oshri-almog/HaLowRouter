"""
Writes JLCPCB assembly (PCBA) files for the SMD parts of the RC32 W5500 hat:
  hardware/fab/jlc/BOM_JLC.csv   (Comment, Designator, Footprint, LCSC Part #)
  hardware/fab/jlc/CPL_JLC.csv   (Designator, Mid X, Mid Y, Layer, Rotation)

Through-hole parts (J1 headers, J2 W5500 module) and the JP1 solder jumper are NOT
assembled by JLC - you solder those yourself.

Run with any Python 3:  python hardware/scripts/export_jlc.py [--no-ldo]
  --no-ldo   leave out the optional LDO (U1, C1, C2); only C3 is assembled.
"""
import csv, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
HW = os.path.normpath(os.path.join(HERE, ".."))
PCB = os.path.join(HW, "rc32_w5500_hat", "rc32_w5500_hat.kicad_pcb")
OUT = os.path.join(HW, "fab", "jlc")
CLI = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Programs", "KiCad", "10.0", "bin", "kicad-cli.exe")

# ref -> (comment, JLC footprint name, LCSC part)
PARTS = {
    "C3": ("10uF 25V X5R 0805", "0805", "C15850"),            # Samsung CL21A106KAYNNNE
    "C1": ("1uF 50V X7R 0805", "0805", "C28323"),             # Samsung CL21B105KBFNNNE
    "C2": ("1uF 50V X7R 0805", "0805", "C28323"),
    "U1": ("AP2112K-3.3TRG1", "SOT-23-5", "C51118"),          # Diodes Inc. 600 mA LDO
}
LDO_REFS = {"U1", "C1", "C2"}
# Extra rotation JLC needs on top of KiCad's angle, per footprint. Keep 0 unless JLC's
# placement preview shows a part turned the wrong way.
ROT_FIX = {"0805": 0, "SOT-23-5": -90}   # JLC preview showed U1 90 deg off

def main():
    no_ldo = "--no-ldo" in sys.argv
    os.makedirs(OUT, exist_ok=True)
    pos = os.path.join(tempfile.gettempdir(), "rc32_hat_pos.csv")
    subprocess.run([CLI, "pcb", "export", "pos", "--format", "csv", "--units", "mm",
                    "--side", "front", "-o", pos, PCB], check=True, capture_output=True)
    rows = list(csv.DictReader(open(pos, newline="")))
    used = [r for r in rows if r["Ref"] in PARTS and not (no_ldo and r["Ref"] in LDO_REFS)]

    with open(os.path.join(OUT, "CPL_JLC.csv"), "w", newline="") as f:
        w = csv.writer(f); w.writerow(["Designator", "Mid X", "Mid Y", "Layer", "Rotation"])
        for r in used:
            fpn = PARTS[r["Ref"]][1]
            rot = (float(r["Rot"]) + ROT_FIX[fpn]) % 360
            w.writerow([r["Ref"], f'{float(r["PosX"]):.4f}mm', f'{float(r["PosY"]):.4f}mm', "Top", f"{rot:g}"])

    groups = {}
    for r in used:
        groups.setdefault(PARTS[r["Ref"]], []).append(r["Ref"])
    with open(os.path.join(OUT, "BOM_JLC.csv"), "w", newline="") as f:
        w = csv.writer(f); w.writerow(["Comment", "Designator", "Footprint", "LCSC Part #"])
        for (comment, fpn, lcsc), refs in groups.items():
            w.writerow([comment, ",".join(sorted(refs)), fpn, lcsc])
    print("wrote", OUT, "parts:", ", ".join(r["Ref"] for r in used))

if __name__ == "__main__":
    main()
