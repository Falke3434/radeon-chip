# Shader-Quellen

Assembliert mit `llvm-mc -arch=amdgcn -mcpu=tahiti -filetype=obj` und
`llvm-objcopy -O binary --only-section=.text`; die Bytes stehen als Arrays in
`src/radeon/radeon_si_gfx.c`.

- `composite_n.s`, `composite_b.s` (+ `prologue.inc`, `dest_and_blend.inc`):
  Composite, nächster Nachbar / bilinear, vormultipliziert (0.45)
- `cs_fill.s`, `cs_copy.s`: Compute-Füllen/-Kopieren (0.45)
- `composite_m.s`: Composite mit Quell-Alphamaske, Volltonfarbe,
  Color1Modulate; Parameterblock (36 Worte) per `s_load` (0.49)

- `gen_composite_t.py` -> `composite_t.s` (0.58): allgemeines Composite
  für Vertex-Arrays -- affine Quellabbildung (Dreiecke beliebiger Lage,
  Kantentest mit Top-Left-Regel, kill), nächster Nachbar/bilinear,
  Maske, Volltonfarbe, Color1Modulate, SrcAlpha, DestAlpha; Parameterblock
  48 Worte per `s_load`.  `python3 gen_composite_t.py` erzeugt die .s-Datei.

`test/`: ein kleiner Interpreter des Assembler-Texts (`emu.py`) und die
Prüfungen `test_comp.py` (15 Operatoren, mit/ohne Ziel-Alpha, bilinear,
gegen die vormultiplizierte Formel) und `test_cs.py` (Füllen/Kopieren
gegen Zufallsdaten), `test_compm.py` (Maske/Farbe/Modulation, 630 Fälle), `test_compt.py`
(composite_t: 220 zufällige Dreiecke/Abbildungen, 56320 Pixel gegen die
Referenz, geteilte Quad-Kante genau einmal gedeckt).
Aufruf: `python3 tools/shaders/test/test_comp.py`.
