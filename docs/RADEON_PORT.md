# radeon.chip – freier Picasso96-Treiber für Radeon-Karten (AmigaOS 4.1)

Ziel: ein freier `.chip`-Treiber für Radeon-Karten, der ohne RadeonHD.chip
und RadeonRX.chip auskommt und später Mesa (mesa.library, radeonsi) direkt
bedient. Läuft auf QEMU-AmigaOne mit durchgereichter Karte und soll auf
echten Amigas (AmigaOne X1000/X5000, Sam460, A1222) genauso laufen.

## 1. Aufbau

| Teil | Dateien | Aufgabe |
|---|---|---|
| Picasso96/AmigaOS | `src/rchip/rchip_lib.c` | Library, ROM-Tag, FindCard-Einsprung |
| | `src/rchip/rchip_board.c` | Resident `RadeonBoard` (Pri 65), Hook in PCIGraphics.card |
| | `src/rchip/rchip_init.c` | HardwareInit: Karte, VBIOS, VRAM, BoardInfo |
| | `src/rchip/rchip_mem.c` | Kartenspeicher (AllocCardMem/FreeCardMem) |
| | `src/rchip/rchip_modes.c` | Modusliste, Resolutions, EDID-Übergabe |
| | `src/rchip/rchip_p96.c` | Anzeige-Funktionen der BoardInfo, Pixeltakte |
| | `src/rchip/rchip_scanout.c` | Bildquelle, Farbtabelle, Moduswechsel |
| | `src/rchip/rchip_accel.c` | 2D über die DMA-Einheit |
| | `src/rchip/rchip_cpu.c` | CPU-Zeichnen, nur wo graphics.library nichts eingetragen hat |
| | `src/rchip/rchip_cursor.c` | Hardware-Mauszeiger, vertikaler Rücklauf |
| | `src/rchip/rchip_gart.c` | GART: Hauptspeicher für die GPU (Fence, Composite, Kopien) |
| Hardware | `src/radeon/` | PCI, Register, VBIOS, AtomBIOS, Modussetzen (`radeon_kms.c`) |
| Fremdcode | `third_party/atom/` | AtomBIOS-Interpreter aus Linux (unverändert) |
| | `third_party/radeon/` | Linux-Header `sid.h`, `si_blit_shaders.h` (unverändert) |
| | `firmware/radeon/` | AMD-Microcode aus linux-firmware (unverändert) |
| Hardware | `src/radeon/radeon_si_gfx.c` | 3D-Einheit starten (SI), 2D, Composite, Compute |
| Hardware | `src/radeon/radeon_si_gart.c` | GART (VM-Kontext 0) wie Linux gmc_v6_0 |
| Werkzeug | `tools/shaders/` | Shader-Quellen (llvm-mc -mcpu=tahiti) |
| Picasso96/AmigaOS | `src/rchip/rchip_gfx.c` | Start der 3D-Einheit im HardwareInit |
| Werkzeug | `src/tools/radeon_probe_main.c`, `src/tools/radeon_gfx.c` | `radeon_probe`: Zustandsbericht, VBIOS-Auszug; `--gfx`: was graphics.library auf der Karte tut und wer es erledigt (Composite je Operator, 2D-Raten), unter jedem Treiber lauffähig |

`include/p96/boardinfo.h` beschreibt die BoardInfo von AmigaOS 4 (Offsets
aus graphics.library und PCIGraphics.card ermittelt).

## 2. Vorgaben: was der Treiber können muss

Maßstab sind Picasso96/graphics.library von AmigaOS 4.1 und der
Funktionsumfang von RadeonHD.chip („Fully Working 2D“ ab 0.32) – plus GART,
voller Grafikspeicher und Mesa.

| Vorgabe | Stand |
|---|---|
| Karte übernehmen, VBIOS von der Karte, AtomBIOS | erledigt |
| Ausgänge DVI / HDMI / DisplayPort, Modi aus der EDID | erledigt (DVI-I bestätigt; HDMI im DVI-Modus, ohne Ton) |
| EDID an graphics.library (automatische Monitorerkennung) | erledigt |
| Moduswechsel 8/16/32 Bit | erledigt (640×480 bis 1920×1080 bestätigt) |
| Farbtabelle in 8 Bit | erledigt |
| Bildschirme größer als die Anzeige (Panning, Ziehen) | eingebaut, ungeprüft |
| Hardware-Mauszeiger, verschwindet bei `SetSprite(FALSE)` | erledigt |
| WaitTOF/WaitVerticalSync: genau einmal pro Rücklauf, kein Hänger | gepollt, wartet auf den nächsten Rücklauf |
| Vertikal-Interrupt | offen (braucht IH-Ring, RLC-Microcode) |
| FillRect, BlitRect, BltBitMap (alle Rasteroperationen) beschleunigt | ab 0.17 3D-Einheit (ein Befehl pro Rechteck), DMA-Einheit als Rückfall und für überlappende Kopien; Kartenspeicher, ab 0.25 mit `BIF_BLITTER` |
| Text (BlitTemplate), Muster, Invertieren beschleunigt | ab 0.19 über die 3D-Einheit |
| Linien, Planar→Chunky beschleunigt | offen; zeichnet graphics.library mit der CPU |
| 3D-Einheit mit Microcode starten | ab 0.14 (Ringtest) |
| Compositing (CompositeTags), auch mit homogenen Texturkoordinaten | ab 0.31 über die 3D-Einheit, ab 0.45 vormultipliziert wie graphics.library, ab 0.49 Quell-Alphamaske, Volltonfarbe, Color1Modulate; Zielmaske, Vertex-Arrays offen |
| GART (DMA zwischen Hauptspeicher und VRAM) | ab 0.46 (Selbsttest beim Start; Composite und Kopien mit Hauptspeicher, Fence im Hauptspeicher) |
| voller Grafikspeicher (auch jenseits des 256-MB-Fensters) | offen, nach GART |
| 3D über Mesa (mesa.library) | offen |

## 3. Vorgaben der Radeon-Hardware

* **Bildquelle:** Adresse in 256-Byte-Schritten (`GRPH_PRIMARY_SURFACE_ADDRESS`
  Bits 7:0 ohne Wirkung), Zeilenlänge in Pixeln, ab AVIVO auf 256 Bytes
  gerundet (Linux `radeon_align_pitch`). Deshalb: jeder Block des
  Kartenspeichers 256-Byte-ausgerichtet (`rchip_mem.c`), jede Zeile ein
  Vielfaches von 256 Bytes (`CalculateBytesPerRow`). Ausschnitt-Start x auf
  4, y auf 2 Pixel ausgerichtet.
* **Byte-Reihenfolge:** Die GPU ist Little Endian. Register über
  `lwbrx`/`stwbrx`; Bildquelle in 16 Bit mit `ENDIAN_8IN16`, in 32 Bit mit
  `ENDIAN_8IN32`; DMA-Ring und -Puffer mit 8in32-Swap; der Füllwert der
  DMA-Einheit wird byte-gedreht geschrieben (Selbsttest stellt das fest).
* **GPU-Adressen:** VRAM-Offset 0 liegt bei `MC_VM_FB_LOCATION` Bits 15:0
  << 24 (auf der Testkarte 0xF400000000). GART/VM sind aus, die DMA-Einheit
  adressiert VRAM physisch – sie erreicht deshalb nur VRAM.
* **DMA-Einheit (SI):** Adressen und Längen dword-ausgerichtet, höchstens
  0xFFFF8 Bytes je Paket, keine Rechtecke (eine Zeile = ein Paket). HDP
  flush, bevor die Engine liest, was die CPU schrieb; HDP invalidate,
  bevor die CPU liest, was die Engine schrieb.
* **Reservierter Bereich:** oben im CPU-sichtbaren Fenster 3 MB (bis 0.45: 2 MB), nicht
  Teil des Kartenspeichers: DMA-Ring (+0), Testbereich (+16 KB),
  Mauszeiger 64×64 ARGB (+32 KB), Shader (+80 KB), 3D-Testbereich
  (+96 KB), GFX-Ring 64 KB (+128 KB), Staging für Text/Muster (+256 KB,
  768 KB), Puffer für überlappende Kopien (+1 MB, 1 MB), GART-Seitentabelle
  (+2 MB, 128 KB), GART-Dummy-Seite (+2 MB + 128 KB).
* **Microcode:** Die 3D-Einheit läuft nur mit AMDs Microcode (PFP, ME, CE;
  später RLC). Sie ist in radeon.chip eingebaut (`firmware/radeon/`), wie
  bei RadeonHD.chip.
* **CPU-Zugriff auf VRAM:** ohne Cache, damit Bildquelle und DMA jeden
  CPU-Schreibzugriff sehen (wie bei RadeonHD.chip).

## 4. Vorgaben von graphics.library (54.256)

* graphics.library trägt vor HardwareInit in jeden Funktions-Slot eine
  **Marke** ein – die Adresse eines Bytes in ihrem Datenbereich, **kein
  Code**. Nach HardwareInit vergleicht sie jeden Slot mit seiner Marke;
  steht sie noch drin, kommt ihre eigene Software-Routine hinein (in den
  Haupt- und den `*FB`-Slot). Ein ersetzter Slot gilt als Hardware.
  Folgen: eine Marke darf nie aufgerufen werden, und graphics.librarys
  Routine gibt es erst nach HardwareInit, und zwar im `*FB`-Slot.
  radeon.chip ersetzt nur, was die Karte selbst macht (FillRect, BlitRect,
  BlitRectNoMaskComplete, WaitBlitter); was die DMA-Einheit nicht kann,
  geht zur Laufzeit an `bi->xxxFB`.
* Mit `BIF_BLITTER` ruft graphics.library Slot 50 auf, wenn er nicht NULL
  ist, und wertet jeden Rückgabewert außer 3 als „erledigt“. Slots, deren
  Bedeutung unter AmigaOS 4 nicht bekannt ist (21–24, 43–52, 57, 65–67),
  bleiben deshalb unangetastet.
* Ohne `BIF_BLITTER` liegen Offscreen-Bitmaps im Hauptspeicher, wo die
  DMA-Einheit ohne GART nicht hinkommt.
* graphics.library greift mit der CPU auf Kartenspeicher zu, ohne immer
  vorher WaitBlitter aufzurufen: jeder beschleunigte Aufruf wartet, bis
  die Engine fertig ist.
* AllocBitMap/FreeBitMap/GetBitMapAttr bleiben NULL; graphics.library
  verwaltet die Bitmaps selbst und holt den Speicher über AllocCardMem.

## 5. Versionen

**0.1:** Karte übernehmen, VBIOS lesen, AtomBIOS parsen; die Bildquelle
des von der Firmware eingeschalteten CRTC auf die Picasso96-Bitmap
umstellen (Linux `dce4_crtc_do_set_base()`).

**0.2:** Farbtabelle (Linux `dce5_crtc_load_lut()` bzw.
`dce4_crtc_load_lut()`), in 8 Bit die Palette, sonst eine Rampe. Nur der
Firmware-Modus wird angeboten.

**0.3:** Angeboten wird die aktive Fläche des Firmware-Modus, nicht der
Ausschnitt; auf SI wird der Skalierer abgeschaltet (amdgpu DC
`dce60_transform_set_scaler()`).

**0.4:** Moduswechsel für DCE4 bis DCE8, portiert aus Linux radeon:
Objekttabelle (Anschlüsse, Encoder, DDC, HPD), FirmwareInfo,
`radeon_compute_pll_avivo()` (gegen das Original über 12594 Takte
verglichen), DDC per GPIO, DP-AUX mit DPCD und Link-Training, Modussetzen
über AdjustDisplayPll, SetPixelClock, SetCRTC_UsingDTDTiming,
DIGxEncoderControl, UNIPHYTransmitterControl bzw. DAC. Modi aus der EDID
(Detailed, Established, Standard Timings; Grenzen von Monitor, TMDS,
DP-Bandbreite). Zeitbasis: PowerPC-Timebase (`GCIT_TimeBaseSpeed`).
Nicht übernommen: Spread Spectrum, HDMI-Audio/Infoframes, FMT-Dithering,
Watermarks (Firmware-Werte bleiben), LVDS/eDP, TV, DVO, externe Encoder,
MST, APUs.

**0.5:** EDID an graphics.library (Callback bei BoardInfo+1714). Modi, die
graphics.library daraus selbst erzeugt, setzt radeon.chip mit dem Timing
aus der ModeInfo.

**0.6:** 2D über die asynchrone DMA-Einheit (SI, ohne Microcode): Ring wie
Linux `cayman_dma_resume()`, Pakete wie `si_dma.c`, HDP flush/invalidate
wie amdgpu `si.c`, Selbsttest beim Start. Hardware-Mauszeiger (Linux
`radeon_cursor.c`), vertikaler Rücklauf gepollt über die Scanposition.

**0.7:** `BIF_BLITTER` gesetzt (vorher lagen Offscreen-Bitmaps im RAM,
BltBitMap lief über die CPU), Kopien im Dword-Format. Workbench wurde
unvollständig gezeichnet.

**0.8:** Ursache von 0.7 gefunden: ein No-op in Slot 50 (siehe
Abschnitt 4). Unbekannte Slots bleiben seitdem unangetastet; jeder
beschleunigte Aufruf wartet wieder auf die Engine.

**0.9:** Fenster schieben/öffnen war langsam, weil alle Zeichen-Slots mit
einfachen CPU-Routinen belegt waren und graphics.library sie deshalb für
Hardware hielt. Jetzt ersetzt radeon.chip nur die beschleunigten Slots.

**radeon_probe `--gfx`:** fragt graphics.library (nur öffentliche V54-Aufrufe,
keine Kartenzugriffe, unter jedem Treiber lauffähig) und zeigt: Board-Daten
mit Treibernamen, ob die Testbitmaps wirklich auf der Karte liegen und wie
viel Kartenspeicher sie kosten, für jeden der 15 Composite-Operatoren mit
`COMPFLAG_HardwareOnly`, ob der Treiber ihn übernimmt (BoardInfo-Slot 50;
`SoftwareFallback` = graphics.library rechnet selbst), Composite-Zeiten
(Standardweg gegen `COMPFLAG_ForceSoftware`) und die Raten von
RectFill/BltBitMap (RTG→RTG, RAM→RTG, RTG→RAM) mit einer Einschätzung
„GPU-like" oder „CPU-like". Einmal unter RadeonHD.chip und einmal unter
radeon.chip laufen lassen und vergleichen. Das beantwortet direkt, ob der
alte Treiber auf der Southern-Islands-Karte einen Composite-Hook hat. Das Werkzeug
gab Text aus, solange eine Bitmap auf der Karte gesperrt war; solange eine
Bitmap gesperrt ist, ist die Karte für alle gesperrt, und das Shell-Fenster,
das den Text zeichnet, braucht die Karte: Stillstand. Jetzt wird vor der
Ausgabe entsperrt, die Ausgabe ist ungepuffert (die letzte Zeile zeigt, wo es
steht) und jede Messschleife hat eine Obergrenze. Von
Hand in den 0.30-Stand eingebaut (Patch des Anwenders), nur im
AmigaOS-Build, nicht in `hostcheck`.

**0.35:** Referenzwerte aus dem Linux-amdgpu-Treiber (Datei
`linux_amdgpu_referenz_fuer_amigaos4_radeon.txt`, Abschnitt 4): Linux schreibt
beim Start die „Golden Registers" (`si_init_golden_registers`), das BIOS der
Karte tut das nicht, und unser Treiber tat es bisher nicht. Betroffen sind
genau die Blöcke, die Composite braucht: `CB_HW_CONTROL` (0x9A10, Farbblock/
Blend-Cache), `DB_DEBUG/2/3`, `PA_SC_MODE_CNTL_1`, `SPI_CONFIG_CNTL`,
`SX_DEBUG_1`, `TA_CNTL_AUX`, `TCP_ADDR_CONFIG`, `TCP_CHAN_STEER_LO/HI`
(Kanalverteilung der Texturzugriffe), `SQ_*`, `VGT_FIFO_DEPTHS`. Neu:
`si_golden_gfx()` in `radeon_si_gfx.c`, je Chip (Tahiti, Pitcairn, Verde,
Oland, Hainan) die Tabelle aus Linux, mit Linux' Regel (Maske 0xFFFFFFFF =
schreiben, sonst lesen/Maske löschen/Wert dazu). Absichtlich nicht
übernommen: Display, Speichercontroller, VM, Takt-Gating, `PA_CL_ENHANCE`,
`PA_SC_FORCE_EOV_MAX_CNTS`, `PA_SC_LINE_STIPPLE_STATE`, `VGT_GS_VERTEX_REUSE`
(setzt `si_gpu_init` schon selbst). Erwartung: Src_Over mit mehreren Pixeln
besteht den Selbsttest; möglicherweise werden auch Füllen/Kopieren schneller
(gleiche Caches/Kanalverteilung). Nicht bewiesen, bis es auf der Karte läuft.
Alte Einträge 0.34 ff. unverändert.

**0.63 -- VBIOS auch für HD 5000/6000 (Evergreen, Northern Islands).**
Noch ungetestet. Diese Chips haben kein ROM_INDEX/ROM_DATA; Linux liest
dort das PCI-Erweiterungs-ROM (radeon_read_bios, bei Misserfolg
radeon_read_disabled_bios: r700_/ni_read_disabled_bios). Da
expansion.library kein ROM-Fenster liefert, wird der ROM-BAR für die Kopie
wie in RadeonHD.chip (0x0102B514) über den VRAM-BAR gelegt: ROM-BAR-Größe
bestimmen, Dekodierung aus, VRAM-BAR auf 0, ROM-BAR an die alte
VRAM-BAR-Adresse, Dekodierung und ROM an, über die CPU-Adresse des
VRAM-BAR lesen, alles zurück (unter Forbid). Liefert das kein 0x55 0xAA,
zweiter Versuch nach der Linux-Freischaltung (BUS_CNTL BIOS_ROM_DIS aus,
VGA-Modus aus, ROM_CNTL SCK_OVERWRITE, danach alles zurück). Mit dem VBIOS
laufen ATOM und der Moduswechsel (DCE4/5 war im kms-Teil schon vorhanden):
EDID, Modi des Monitors, 8-Bit-Palette. Unverändert für DCE4/5: keine
Beschleunigung, kein DPM (Starttakt), Watermarks der Firmware, kein Ton.
Southern/Sea Islands lesen das VBIOS weiter über ROM_INDEX/ROM_DATA.

**0.62 -- Diagnose für HDMI-Ton (nur Log, kein anderes Verhalten).**
Ergänzung (noch ungetestet auf der Karte): vollständige Ton-Diagnose, Anzeige-Seite und
HD-Audio-Codec, damit jedes Log den ganzen Ton-Zustand enthält.
- EDID: die Ton-Angaben des CEA-Blocks ins Log (`kms: audio: ...`), nach
  Linux drm_edid.c: Basic Audio, jeder Short Audio Descriptor (Format,
  Kanäle, Abtastraten, Bit-Tiefe), Lautsprecher-Belegung, HDMI-VSDB mit
  physischer Adresse und Latenzen. Beim Start und nach einem
  Anschlusswechsel. Analoge Ausgänge und DVI-Monitore ohne CEA-Block melden
  „kein Ton“.
- PCI: die HD-Audio-Funktion der Karte (Klasse 0403, ATI) wird gesucht und
  ins Log geschrieben (`audio: ...`): IDs, Name, Steckplatz (gleicher wie die
  GPU oder eigener, z. B. QEMU ohne multifunction=on), Subsystem, Command-
  Register, BAR0 mit Größe, Interruptleitung/-pin. Nur
  Konfigurationsraum gelesen. Auch im Bericht von radeon_probe.
- Anzeige-Seite (neu rchip_audio.c, nur radeon.chip), nach Linux dce6_afmt.c /
  evergreen_hdmi.c: Audio-Endpunkte („AZ pins“, DCE6: 6, Oland 2, DCE8 7/3)
  über AZ_F0_CODEC_ENDPOINT_INDEX/DATA – Anschlussart, Ton an/aus, Senke auf
  HDMI/DP, Lautsprecher, Lipsync, HBR, alle belegten Audio-Deskriptoren,
  Sink-Info mit Name. Nur das Index-Register wird geschrieben. Audio-Takt
  (DCCG Audio DTO). Jeder DIG/AFMT-Block: Modus (DVI/HDMI/DP), an/aus, Crtc,
  Ton-Quelle (AZ pin), HDMI-Control/Status, Audio-Pakete, ACR mit N/CTS für
  32/44,1/48 kHz, Infoframes, AV-Mute. Beim Start und einmal nach dem ersten
  Modus-Wechsel; der Block des Monitors ist markiert
  (`radeon_kms_dig_encoder`).
- HD-Audio-Seite (nur radeon.chip; radeon_probe bleibt nur lesend):
  Register des Controllers (Version, GCAP mit Stream-Zahlen, GCTL,
  STATESTS, Interrupts, CORB/RIRB). Ist der Controller frei (keine
  Befehlsringe, keine Interrupts an), wird er wie Linux azx_init_chip()
  aus dem Reset geholt, die Befehlsringe CORB/RIRB werden gestartet (eine
  Seite Speicher, gepollt, ohne Interrupt), bei keiner Antwort das
  Immediate-Command-Interface versucht. Abgefragt werden nur GET-Befehle:
  Codec-Hersteller/Revision, Funktionsgruppe (Abtastraten, Bit-Tiefen,
  Formate), jedes Widget: Konverter (Stream/Kanal, digital an/aus), Pins
  (HDMI/DP, Pin-Config-Default, Pin-Sense mit Monitor/ELD gültig),
  Verbindungslisten. Danach Ringe gestoppt, Speicher frei, war der
  Controller im Reset, wird er wieder in den Reset gesetzt; Bus-Master-Bit
  wie vorgefunden. Wird er schon benutzt: nur Register gelesen.
- Ton-Prüfung der PCI-Funktion jetzt am Ende von InitCard (vorher früh),
  damit alle Ton-Zeilen zusammen stehen.
- EDID-Log: doppeltes Leerzeichen bei den Bit-Tiefen weg; bei AC-3, MPEG,
  MP3, AAC, DTS, ATRAC steht jetzt „max N kbit/s“ (Byte 3 × 8).
- Ton über HDMI und DisplayPort, Anzeige-Seite wie Linux (radeon_audio.c,
  dce6_afmt.c, evergreen_hdmi.c; DCE6 und DCE8, noch ungetestet): Ein
  HDMI-Monitor (HDMI-VSDB, auch an DVI- oder DP-Buchse mit Adapter) bekommt den
  HDMI-Encoder-Modus statt DVI (atombios_get_encoder_mode mit radeon.audio =
  auto), PLL mit HDMI-24-bpp-Angabe. Beim Start alle Audio-Pins aus
  (radeon_audio_init); meldet der Monitor Ton (Basic Audio oder
  Audio-Datenblock), wird ein freier Pin eingeschaltet (radeon_audio_detect),
  sonst bleibt er aus. Ton-Daten fließen nur im HDMI- oder DP-Modus; ein
  DVI-Monitor ohne HDMI-VSDB bleibt im DVI-Modus (wie Linux).
  HDMI-Moduswechsel (radeon_audio_hdmi_mode_set): AV-Mute, Lautsprecher, SADs,
  Latenz in den Pin, Audio-Takt (DTO0 = 24 MHz / Pixeltakt), VBI/GC-Pakete,
  Farbtiefe, ACR (N/CTS aus der Linux-Tabelle bzw. berechnet), Audio-Pakete,
  Pin-Auswahl, AVI-Infoframe, Mute aus; ohne Ton nur Farbtiefe und
  AVI-Infoframe. DisplayPort mit Ton (radeon_audio_dp_mode_set): Lautsprecher
  (DP), SADs, Latenz, DTO1 aus dem VCO des Anzeigetakts (vco_freq wie
  radeon_atom_get_clock_info), Audio-Pakete, Pin, AVI-Infoframe. Encoder an/aus:
  evergreen_hdmi_enable bzw. evergreen_dp_enable (Secondary Stream).
  AVI-Infoframe wie drm_hdmi_avi_infoframe_from_display_mode mit der
  CEA-Modustabelle aus drm_edid.c (include/radeon/radeon_cea_modes.h, erzeugt
  von tools/cea_gen.py). DCE4/5 bleiben im DVI-Modus (dort noch kein Ton).
  Auf der Karte bestätigt (Log 0.62.2, R9 270X am HDMI-TV): DIG5 im HDMI-Modus,
  AZ-Pin 0 an mit HDMI-Senke, Lautsprecher und SADs aus der EDID (LPCM, AC-3
  6 Kanäle 640 kbit/s), DTO 24000/Pixeltakt, ACR N/CTS für 640x480 und
  1920x1080 wie Linux, AVI- und Audio-Infoframe gesendet (VIC 1 4:3, VIC 16
  16:9), Samples freigegeben; Bild unverändert. Hörbarer Ton braucht noch die
  HD-Audio-Seite (Controller liest nur Nullen, vermutlich D3 -- ein
  AHI-Treiber muss die Funktion wie Linux auf D0 setzen).
- Fehler behoben (HD 6950/Cayman, Log vom 2.12.): Auf Karten ohne gelesenes
  VBIOS (Evergreen/Northern Islands) war die Zeitbasis nicht geöffnet; die
  Reset-Wartezeit der HD-Audio-Abfrage lief dadurch endlos, InitCard kam nie
  zurück, nach dem Kickstart kein Bild. Jetzt öffnet die Abfrage die Zeitbasis
  selbst (sonst rührt sie den Controller nicht an), und alle Wartezeiten dort
  sind zusätzlich nach Schritten begrenzt.
- Ton-Diagnose: ACR „auto send“ richtig angezeigt, AFMT-Status als
  „Audio-Stream vom HD-Audio-Controller“ benannt, vor dem ersten
  Moduswechsel „no DIG assigned yet“ statt „DIG-1“.

**0.61 -- Aus dem Vergleich mit RadeonHD 3.7: SrcAlpha, Golden Registers, DPMS, PEX-Brücke, Monitor-Prüfung, GPU-Reset, VBlank-Interrupt.**
Auf der Karte bestätigt (QEMU, R9 270X): Emotion ohne Streifen, Golden Registers wie Linux
(Probe: übrige Unterschiede von si_gpu_init, Index-Paar PCIE_INDEX/DATA, 28-Bit-Register),
VBlank-Interrupt (Selbsttest ok), DPMS (Monitor „kein Signal“, Bild nach Mausbewegung wieder da).
Nicht ausgelöst: GPU-Reset, Monitor-Wechsel, PEX-Brücke.
Nachträglich nur Text: DPM-Zeile „no display“ statt „0x0“ bei DPMS aus; Text zum
Interrupt-Ring beim DPM-Start; Probe vergleicht Golden Registers nur noch unter der Maske
und nennt 0x30/0x34 PCIE_INDEX/PCIE_DATA.
- Composite: ohne `COMPTAG_SrcAlpha` ist der Faktor 1.0, auch bei
  SrcAlphaOverride (RadeonHD 3.7 bei 0x01025BA0 lädt dann 1.0f). Bis 0.60
  wurde das Override-Flag ohne Tag übergangen, das Alpha-Byte der Quelle
  entschied (Emotion: flags 0x1D). Beide Stellen (Rechteck, Vertex-Array).
- Golden Registers: die ganze Tabelle (radeon_golden.c, Linux amdgpu
  `si_init_golden_registers`) wird am Anfang geschrieben, vor DPM,
  Speichercontroller-Takt und Engines (`radeon_golden_apply_all`,
  rchip_init.c), also auch Anzeige, Speichercontroller, VM, Audio. Der
  Grafikteil wie bisher noch einmal in si_gpu_init. Nicht dabei (wie bisher):
  die RLC- und Clock-Gating-Tabellen (`*_golden_rlc_registers`,
  `*_mgcg_cgcg_init`), die Linux in derselben Funktion schreibt.
- DPMS: `SetDPMSLevel` schaltet die Anzeige wirklich aus/an (Linux
  DRM-Helfer: aus = Encoder, dann CRTC; an = CRTC, dann Encoder; LUT neu,
  danach `radeon_pm_compute_clocks` = rchip_dpm_display ohne/mit Modus).
  Vor dem ersten eigenen Moduswechsel (Firmware-Modus) nur der CRTC.
- PLX PEX 8111/8112 über der Karte: Blind Prefetch wie RadeonHD
  (rchip_bridge.c, Konfig 0x48 |= 1, indirektes Register 0x0C; 8111 dazu
  Prefetch-Größe 1 und Latency 0xFF). Das Löschen der ISA/VGA-Bits der
  Brücken, das RadeonHD im selben Durchgang macht, ist nicht übernommen.
- Monitor-Prüfung beim Moduswechsel (RadeonHD rhdHPDCheck): fühlt der
  Hot-Plug-Pin des benutzten Anschlusses keinen Monitor mehr und ein anderer
  schon, wird dieser per DDC/AUX geprüft und der Modus dort gesetzt
  (`radeon_kms_hpd_check`). Anschlüsse ohne HPD (VGA) bleiben unberührt.
- GPU-Reset bei Hänger (Fence kommt nicht, 500 ms): Linux `si_asic_reset`
  (nur Soft-Reset, wie Linux mit radeon_hard_reset=0) mit
  `si_gpu_check_soft_reset`/`si_gpu_soft_reset` und
  `evergreen_mc_stop`/`_resume`, danach si_gpu_init, RLC, CP, Ringtest,
  2D-Zustand, alte Fences als erledigt (eine neue Fence vom Engine), DMA-
  Engine und Interrupt-Ring falls zurückgesetzt, GART-Register falls VM-Block
  zurückgesetzt, Modus neu gesetzt. Höchstens 3-mal je Start. Nicht wie
  Linux: kein `atom_asic_init` und kein PM-Resume (si_resume).
- VBlank-Interrupt (rchip_irq.c): IH-Ring im reservierten VRAM
  (0x030000, 64 KB) nach Linux `si_irq_init`, Handler nach `si_irq_ack`/
  `si_irq_process`, in `bi->HardInterrupt` eingetragen und mit
  AddIntServer(MapInterrupt) angemeldet (wie RadeonHD), `SetInterrupt`
  schaltet die VBlank-Quelle des CRTC. `BIF_VBLANKINTERRUPT` nur nach
  Selbsttest (mindestens 2 Interrupts in 200 ms); Interruptleitung 0xFF oder
  nichts angekommen: wie bisher ohne Interrupt.

**0.60h -- YUV-Bitmaps an graphics.library, Fence zweimal lesen, Testschalter rm_vram.**
Log 0.60g: Emotion legt sein Videobild in ein Bitmap mit Format 19
(YUV420P, planar) im Kartenspeicher; FillRect darauf nahm radeon.chip als
4 Byte pro Pixel (`rchip_format_bpp`) und zeichnete über das Bild hinaus.
mpv: keine Aufrufe der Kopiermethoden, keine abgelehnte CPU-Sicht; Puffer
mit Flags 0x114 landen in Heap 4 (Kartenspeicher, nur GPU), RadeonHD gibt
sie (Probe bei Tester 2) im Hauptspeicher mit CPU-Sicht heraus.
- 2D-Slots (Fill, Blit, BlitNMC, Invert, Template, Pattern): Bitmaps außer
  8/16/24/32-Bit-RGB gehen an die Routine von graphics.library (…FB), ohne
  sie wird nichts gezeichnet statt falsch. Log einmal je Slot und Format.
- Fence im Hauptspeicher: `fence_lost` las den Wert vor der Prüfung „Ring
  leer, GPU idle“; wurde der Wartende dazwischen aufgehalten, war die GPU
  fertig und der Fence geschrieben, gemeldet wurde aber verloren. Jetzt wird
  nach der Prüfung bis 2 ms nachgelesen; ist er da, bleibt er im
  Hauptspeicher (Log `fence in main memory there on the second read`, in
  der Statistik `fence ... late (second read), kept`). Erst wenn er dann
  noch fehlt, zurück ins VRAM wie bisher.
- Testschalter `ENV:radeon.chip/rm_vram` = off (gelesen vom DOS-Prozess der
  DPM-Einstellungen nach dem Start): Heap 4 wird nicht benutzt, solche
  Puffer kommen ins GTT wie bei RadeonHD. Standard unverändert.

**0.60g -- Mehr Log für Videoplayer (nur Log, kein anderes Verhalten).**
Befund 0.60f (QEMU, R9 270X): Emotion zeigt senkrechte Streifen, das Bild
schwach dahinter; Falke_34s mpv (libplacebo über mesa.library) ein rotes Bild
mit grün/gelben Kanten und meldet „mesa.library delivers wrong data for PBO
texture uploads“. Mit RadeonHD.chip ist beides richtig. Das Log von 0.60f
zeigte nicht, was die Programme aufrufen: Composite-Aufrufe nur die ersten 4,
Rückfallgründe nur 24 Zeilen (vor dem Video verbraucht).
- Composite: jede neue Aufrufart einmal (`composite: new kind #n: op, source
  fmt/Größe/Ort, destination fmt/Größe/Ort, flags, scale, mask, vertex
  array`), jeder neue Rückfallgrund einmal (`... -- first time`), danach wie
  bisher höchstens 24 Wiederholungen.
- 2D-Slots: Bitmaps mit einem Format außer 8/16/24/32-Bit-RGB (YUV, ALPHA8)
  einmal je Slot und Format (`rchip_format_bpp()` nimmt sie als 4 Byte).
- RM: die nicht umgesetzten Methoden (+24, +84, +88, +100, +104/+108 Kopien,
  +112, +116) melden Aufrufe mit den ersten acht Argumenten (erste 8, dann
  jede 256.); Rückgabe unverändert (0, Kopien -1). AllocBuffer: jedes neue
  Paar (Flags, Heap) einmal. LockView: jede neue abgelehnte Kombination
  (Flags, Heap, Grund) einmal, dann jede 256.
Spur: RadeonHD (Probe unter Tester-Tahiti) gibt auch Puffer mit
VRAM-Wunsch (Flags 20/276) mit CPU-Sicht im GTT heraus; radeon.chip legt sie
in Heap 4 ohne CPU-Sicht, die Kopiermethoden fehlen.

**0.60f -- Leistungsstufe auto/low/high, Standard high.**
Log 0.60e: RLC läuft, CGCG aus wie Linux, aber unter Mesa-Last 6..24 %
3D-Auslastung und 80..94 % der Zeit Stufe 0, sonst Stufe 1; die Zeit in
den Zeichenfunktionen stieg dabei von ~70 auf 500..800 ms je 5 s. Der SMC
regelt wie unter Linux nach Last; unter QEMU ist die CPU der Engpass, die
Karte hat wenig zu tun, und jede gewartete Operation dauert bei
300/150 MHz länger.
- Linux power_dpm_force_performance_level (auto/low/high) über
  `radeon_dpm_si_force` -> radeon_pm_force_level (adapted, wie
  radeon_set_dpm_forced_performance_level); radeon.chip setzt nach dem
  späten DPM-Start **high** (Lüfter/Thermik bleiben beim SMC).
- Info-Block Version 3: `dpm_force_req` (Werkzeug schreibt 1+Stufe), die
  DPM-Monitor-Task setzt es innerhalb 0,1 s um.
- ENV:radeon.chip/dpm_level = auto|low|high: ein DOS-Prozess (gestartet aus
  der Monitor-Task, sobald dos.library da ist; NP_WindowPtr -1, kein
  Requester) wartet auf ENV:, liest einmal und meldet den Wunsch über
  denselben Weg.
- RadeonInfo 0.60f: Auswahl "Performance level" (sofort) und "Save"
  (SetVar GVF_SAVE_VAR -> ENV: und ENVARC:).
- Anzeigefehler behoben: dpm_forced ist Linux enum (1 low, 2 high);
  RadeonInfo und radeon_probe zeigten low/high vertauscht.
- Monitorzeile zeigt die gesetzte Stufe (target .., high).

**0.60e -- RLC und Clock-Gating wie Linux (si_rlc_resume).**
Log 0.60d (Workbench, Quake 2, Half-Life): unter 35..70 % Last blieb der
SMC zu 90..100 % auf Stufe 0 (300/150 MHz); Stufe 3 nur kurz im Leerlauf
nach Moduswechseln. Laut `si_populate_smc_t` schaltet er schon bei rund
6 % Aktivität hoch -- er sah die Last also nicht.
Gegenprobe ohne Hardware: der ganze DPM-Code (si_dpm_init, si_dpm_enable,
late enable, Moduswechsel) mit dem VBIOS der Karte (GPU-Z, 128 KB) gegen
eine nachgebildete Registerfläche, einmal x86 (Little Endian, wie Linux),
einmal PowerPC Big Endian unter qemu-ppc: alle 23419 Registerschreib-
zugriffe einschließlich SMC-SRAM gleich. Die Portierung rechnet also wie
Linux; ein Endian-Fehler in den SMC-Tabellen (PowerTune, CAC, DTE) ist
ausgeschlossen.
Verbleibender Unterschied: Linux startet in `si_startup` -> `si_irq_init`
den RLC (`si_rlc_resume`: Mikrocode, `si_init_pg`, `si_init_cg`,
Lastverteilung, Start), radeon.chip nie. Die Karte stand mit
`RLC_CGCG_CGLS_CTRL 0x3` da (grobes Clock-Gating des Grafikteils an, aber
kein RLC, der es führt); Linux schaltet CGCG für SI ab (cg_flags ohne
GFX_CGCG) und MGCG/LS u. a. ein.
- Neu aus Linux, unverändert generiert: si_rlc_resume/stop/start/reset,
  si_init_pg, si_init_cg, si_update_cg und alle Gating-Funktionen,
  si_get_csb_size/si_get_csb_buffer, rv370_pcie_rreg/wreg,
  r600_uvd_ctx_rreg/wreg, radeon_ucode_print_rlc_hdr; clearstate_si.h,
  clearstate_defs.h; Shim: struct radeon_rlc, struct si_asic,
  RREG32_PCIE/UVD_CTX. 184 Blöcke, alle gleich der Linux-Quelle.
- Angepasst (markiert, tools/dpm/adapted_si.inc): sumo_rlc_init ohne
  radeon_bo (Puffer im reservierten VRAM-Block bei +0x00C000, 32 KB);
  si_rlc_resume über einen Wrapper erreichbar.
- Glue: cg_flags/pg_flags wie Linux radeon_asic.c, pcie_reg_mask 0x7ff,
  has_uvd = false (radeon.chip startet UVD nicht; Linux setzt es ebenso,
  wenn UVD nicht startet). `radeon_dpm_si_rlc()` lädt `<chip>_rlc.bin`
  (linux-firmware, neues Format) und startet den RLC.
- radeon_si_gfx.c: Haken zwischen si_gpu_init und CP-Start (dort, wo
  Linux si_rlc_resume aufruft); rchip_gfx.c ruft darüber den RLC auf.
- Monitorzeile/Probe: Speichertakt jetzt wie Linux aus der Stufentabelle
  (die MPLL-Dekodierung stimmt nur für die Boot-Einstellung, 0.60d zeigte
  699 statt 1400 MHz).
Mit der Nachbildung geprüft (LE und BE gleich, CGCG danach aus, Clear-State
908 Dwords). Auf der Karte noch nicht getestet.

**0.60d -- DPM im Betrieb protokolliert (Treiber und radeon_probe).**
Bis 0.60c stand die DPM-Stufe nur beim Start und bei Moduswechseln im Log;
ob der SMC unter Last (z. B. Quake 2 über mesa.library) hochschaltet, war
nicht zu sehen. Keine Änderung an der Energieverwaltung selbst.
- `radeon_si_live_read()` (radeon_golden.c): aktuelle Stufe und Ziel
  (`TARGET_AND_CURRENT_PROFILE_INDEX`), Kern- und Speichertakt aus SPLL/MPLL,
  Temperatur, Lüfter-Tastgrad, Busy-Bit; nur direkte Register, nur lesen.
- radeon.chip: Task "radeon.chip dpm monitor" ab dem ersten Moduswechsel,
  Abtastung alle 100 ms, alle 5 s eine Zeile `dpm: 5 s: 3D engine busy ..,
  time per level .., now level .. (target ..), PLL engine .. MHz, memory ..
  MHz, .. C, fan ..` (reine Leerlauf-Wiederholung höchstens einmal pro Minute).
- radeon_probe `--watch`: pro Sekunde zusätzlich dieselben Werte
  (`watch: Ns: dpm: ...`) bei Southern-Islands-Karten.

**0.60c -- Absturz beim ersten Moduswechsel.**
Mit 0.60b lief die DPM-Initialisierung durch (4 Zustände aus dem VBIOS,
`dpm initialized`), beim ersten SetGC (640x480) folgte ein DSI auf Adresse
0. Zugeordnet mit der Symboltabelle: `ni_dpm_get_mclk+0x24`,
`requested_state->performance_level_count` mit `requested_state == NULL`.
Aufgerufen von `dce6_program_watermarks` (über `radeon_bandwidth_update`).
`eg_pi->requested_rps` füllt erst der erste Zustandswechsel
(`si_dpm_pre_set_power_state`). Linux macht diesen in
`radeon_pm_late_init()` am Ende von `radeon_modeset_init()`, also vor dem
ersten Moduswechsel; radeon.chip rief die Wasserzeichen schon davor auf.
- Glue: `radeon_dpm_si_late()` = Ende von `radeon_modeset_init`
  (`mode_config_initialized`, `radeon_pm_late_init`), aufgerufen über
  `rchip_dpm_late()` am Ende von InitCard; jeder Moduswechsel danach wie
  Linux: `radeon_bandwidth_update` + `radeon_pm_compute_clocks`.

**0.60b -- Absturz beim Start, echte Ursache.**
0.60a stürzte genauso ab. Die Vermutung aus 0.60a (kzalloc(0)) war falsch.
Mit der radeon.chip aus 0.60a zugeordnet: Absturzadresse = `si_dpm_init`,
Befehl `lwz r9,4(r9)` mit r9 = 0x20, also
`rdev->pm.power_state[1].clock_info` bei `power_state == NULL`. Diese
Prüfung steht in Linux `si_parse_power_table()`; `power_state[]` füllt
Linux in `radeon_atombios_get_power_modes()`. Die 0.60-Fassung dieser
Funktion las nur den Thermal-Controller und ließ das weg.
- `radeon_atombios_get_power_modes` jetzt wie Linux (nur der Fall für
  PowerPlay-Revision 1-3 fehlt, den es bei SI nicht gibt);
  `radeon_atombios_parse_power_table_4_5/_6`,
  `radeon_atombios_parse_pplib_clock_info/_non_clock_info`,
  `radeon_atom_get_max_voltage` unverändert aus Linux dazugeneriert.
- Die Änderungen aus 0.60a (kzalloc(0) wie Linux, Absicherung in
  `radeon_pm_init_dpm`) bleiben; sie entsprechen Linux bzw. schützen den Start.

**0.60a -- Absturz beim Start mit 0.60 behoben.**
0.60 stürzte während der Hardware-Initialisierung ab (DSI, Lesezugriff auf
Adresse 0x24, kein Workbench-Start). 0x24 ist `ps_priv` in `struct
radeon_ps`: `si_dpm_enable()` las den Boot-Zustand über einen NULL-Zeiger.
Im Log fehlten die Zeilen `== power state ==`, also endete `si_dpm_init()`
vorher mit einem Fehler; Linux prüft dessen Rückgabewert nicht.
Vermutete Ursache (falsch, siehe 0.60b):
`radeon_kzalloc(0)` lieferte NULL, Linux liefert `ZERO_SIZE_PTR`. Eine
PowerPlay-Tabelle mit 0 Einträgen wurde so zu -ENOMEM in
`r600_parse_extended_power_table()`.
- `radeon_kpi.h`: `kzalloc`/`kcalloc`/`kzalloc_obj` mit Größe 0 liefern wie
  Linux `ZERO_SIZE_PTR`, `kfree` übergeht ihn (betrifft nur Linux-Code:
  atom.c und DPM; `radeon_kzalloc()` selbst unverändert).
- `radeon_pm_init_dpm` (adapted): Fehler von `radeon_dpm_init()` oder
  fehlender Boot-Zustand -> eine Fehlerzeile mit Fehlercode, Anzahl der
  Zustände und Boot-Zustand, dann `dpm_failed` vor jedem Registerzugriff
  der Energieverwaltung. radeon.chip hebt dann wie bis 0.59 die Takte an,
  der Start läuft weiter.

**0.60 -- Dynamische Energieverwaltung (Linux SI DPM) und Lüfter.**
Bis 0.59 setzte radeon.chip die Takte einmal beim Start fest auf die
höchste PowerPlay-Stufe (1070/1400 MHz) und ließ sie dort; Lüfter und
Temperaturgrenze blieben bei der Voreinstellung des VBIOS. 0.60 macht es
wie Linux radeon mit `radeon.dpm=1`:

* **Code:** `si_dpm.c` und `si_smc.c` unverändert aus Linux (Baum
  4dce97c6c265, wie atom.c), dazu alle Funktionen, die sie aus anderen
  Linux-Dateien brauchen (r600_dpm.c, rv770_dpm.c, btc_dpm.c, ni_dpm.c,
  radeon_atombios.c, radeon_pm.c, si.c, ni.c, r600.c, radeon_uvd.c,
  radeon_ucode.c, vce_v1_0.c, evergreen.c, radeon_display.c) -- per Skript
  herausgezogen (`tools/dpm/`), je Linux-Datei eine `src/radeon/dpm/lx_*.c`
  mit Datei und Zeile an jeder Funktion. Geprüft: alle 31 Dateien in
  `third_party/radeon/dpm/` gleich dem Linux-Original, alle 137
  Funktionsblöcke und 23 Typblöcke zeichengleich mit der angegebenen
  Linux-Zeile. Angepasst (markiert „ADAPTED“, mit Grund) nur, was an der
  DRM-Struktur hängt: CRTC-Liste (`r600_dpm_get_vblank_time/_vrefresh`,
  `radeon_pm_compute_clocks_dpm` laufen über `mode_info.crtcs[]`),
  `radeon_pm_init_dpm`/`late_init` ohne sysfs/hwmon, von
  `radeon_atombios_get_power_modes` nur der Teil Thermal-Controller,
  `radeon_atom_get_clock_info` mit rdev statt drm_device.
* **Ablauf wie Linux:** `radeon_pm_init` (FirmwareInfo, Thermal-Controller,
  si_dpm_init, si_dpm_setup_asic mit MC-Mikrocode, si_dpm_enable = SMC im
  Boot-Zustand) an der Stelle, an der bisher statisch hochgetaktet wurde;
  nach dem ersten Moduswechsel `radeon_pm_late_init` (Temperaturbereich,
  Umschalten in den Leistungszustand); nach jedem weiteren Moduswechsel
  `radeon_bandwidth_update` (dce6-Wasserzeichen, Zeilenpuffer) und
  `radeon_pm_compute_clocks`. Vor jedem Umschalten wartet der Treiber mit
  gehaltener Engine-Sperre, bis 3D- und DMA-Einheit leer sind (Linux: Ringe
  leerlaufen lassen unter ring_lock).
* **Mikrocode:** SMC-Firmware aus linux-firmware (`<chip>_smc.bin`,
  `<chip>_k_smc.bin`, `banks_k_2_smc.bin`, neues Format mit Kopf), MC
  `<chip>_mc.bin` bzw. `si58_mc.bin`, ausgewählt wie
  `si_init_microcode()`, geprüft mit `radeon_ucode_validate`. R9 270X
  (1002:6810 rev 00): `pitcairn_smc.bin`.
* **Rückfall:** Startet DPM nicht, setzt radeon.chip die Takte wie 0.54..0.59
  statisch (radeon_atom_raise_clocks).
* **Bewusste Unterschiede zu Linux:** kein Interrupt-Ring (der Thermal-
  Interrupt, mit dem Linux in den Thermal-Zustand schaltet, wird nicht
  bedient; die Drosselung des SMC an der DPM-Thermalgrenze läuft wie in
  Linux); keine RLC (Linux startet sie vor DPM, si_dpm.c benutzt sie nicht);
  kein PCIe-Root-Port/ACPI auf dem AmigaOne (keine PCIe-Gen-Umschaltung,
  wie Linux ohne Root-Port); eine CRTC.
* **Anzeige:** Info-Block Version 2 (Stufentabelle, Boot-Zustand,
  Thermal-Controller, Lüftertabelle), RadeonInfo 0.60 (Stufenliste mit der
  laufenden Stufe aus TARGET_AND_CURRENT_PROFILE_INDEX, Lüfterregelung,
  Thermalgrenze), `radeon_probe --hw` Abschnitt „dynamic power management“
  (nur direkte Register + Info-Block).
* Ungetestet auf der Karte; zu prüfen im Log: „dpm initialized“, die
  Stufentabelle nach dem ersten Moduswechsel, kein Flackern beim
  Speichertakt-Wechsel.

**0.59 -- COMPFLAG_IgnoreDestAlpha lässt das Ziel-Alpha stehen (MACE-Schrift).**
Ergebnis 0.58d: MACE färbt jede Textzeile in zwei Schritten. (1) Src,
gefiltert und verkleinert, von der weißen Glyphen-Vorlage in eine kleine
Text-Bitmap (Alpha danach 1..255, richtig). (2) Src mit Vollfarbe
(Türkis, 0x00CCFF) und COMPFLAG_IgnoreDestAlpha über dieselbe Bitmap:
die Farbe soll ersetzt werden, die Abdeckung im Alpha-Kanal bleiben. Log:
Alpha vorher 0x91, nachher 0xFF, Pixel FF00CCFF -- radeon.chip schrieb
das Alpha mit (Src: 1.0), die ganze Text-Bitmap wurde deckend, also ein
Balken. Jetzt schreibt der Farbpuffer bei IgnoreDestAlpha nur R, G, B
(CB_TARGET_MASK 0x7 für den Aufruf, danach wieder 0xF); gelesen wird das
Ziel-Alpha wie bisher als 1. Gilt für alle drei Composite-Shader. Neuer
Selbsttest 8 beim Start: Src mit Vollfarbe in vier Pixel mit Alpha 0x00,
0x40, 0x91, 0xFF -- Farbe ersetzt, Alpha unverändert („keep destination
alpha ok“); schlägt er fehl, bleibt es beim alten Verhalten. Die
Diagnose-Zeilen aus 0.58c/0.58d sind entfernt.

Noch offen (nicht Teil dieses Fixes): Das Composite schreibt in Bitmaps
mit Alpha die Farbe vormultipliziert (aus 01FFFFFF wird 01010101),
graphics.library speichert nicht vormultipliziert. Für die MACE-Schrift
ohne Belang (Schritt 2 ersetzt die Farbe), bei anderen Programmen
möglicherweise dunklere Ränder.

**0.58d -- Diagnose MACE-Schrift, zweiter Anlauf (nur Log).**
Ergebnis 0.58c: Die Schrift-Bitmaps von MACE haben ihr Alpha (Glyphen-
Quelle 0x00..0xFF gemischt, Text-Bitmaps 320x18 Alpha 1..255). Das Alpha
geht also erst in einem späteren Composite-Schritt in radeon.chip
verloren. Dieser Schritt fehlte im Log: 0.58c protokollierte nur die
ersten 48 Quell-Bitmaps und keine Aufrufe mit Vollfarbe
(COMPSRC_SOLIDCOLOR), die Grenze war vor dem Menü erreicht. 0.58d
protokolliert je Art des Aufrufs (Operator, Flags, Vollfarbe, Maske und
ihre Tiefe, Vertex-Array) und Ziel-Bitmap einen Eintrag („cdiag n“, höchstens
64): Tags, Alpha von Quelle/Maske im gelesenen Bereich, Ziel vorher und
nachher. Die Diagnose aus 0.58c ist entfernt. Sonst keine Änderung.

**0.58c -- Diagnose MACE-Schrift (nur Log).**
Test 0.58b: Schrift weiter als deckende Balken -- die Vermutung aus 0.58b
(Ziel-Alpha) war nicht die Ursache. Unter RadeonHD.chip zeigt MACE die
Schrift richtig. Felsen/Symbole mit Alpha sind richtig, nur die
Schrift-Texturen nicht; SDL2 (render/amigaos4) färbt Texturen mit
SetTextureColorMod auf der CPU ein (ReadPixelArray der Textur, zweite
Bitmap über LockBitMap). 0.58c schreibt für die ersten 48 Quell-Bitmaps
einer Composite-Operation (jede einmal) die Alpha-Bytes des
Quellrechtecks ins Log („composite diag: ...“), gelesen nach Abarbeitung
der anstehenden Zeichenbefehle -- also so, wie die 3D-Einheit sie liest.
Alles 0xFF: die Bitmap ist schon vor dem Composite deckend; gemischte
Werte: das Composite verliert das Alpha. Sonst keine Änderung.

**0.58b -- Ziel-Alpha auf nicht sichtbaren Bitmaps.** (Die unten genannte
Ursache war eine Vermutung; der Test hat sie nicht bestätigt, siehe 0.58c.
Die Änderung bleibt, sie entspricht graphics.library.)
Test 0.58 (MACE): Vertex-Arrays laufen (Log: 481274 Vertex-Arrays auf der
3D-Einheit, keine Fallbacks während des Spiels), Hintergrund, Logo,
Asteroiden und Symbole richtig; Schrift und Beschriftungen aber als
deckende türkise Balken (mit schwach sichtbarem Text, z. B. „OK“).
Ursache: Ein Ziel mit BMEF_VISIBLE oder BMEF_DISPLAYABLE galt als „ohne
Alpha“ (Da = 1).  SDL2 (render/amigaos4, OS4_AllocBitMap) legt alle
Texturen und Render-Targets mit BMATags_Displayable an; Text, der in ein
gelöschtes (transparentes) Target gezeichnet wird, bekam so überall Alpha
1 -- das Target wurde deckend.  Jetzt zählt nur die gerade angezeigte
Bitmap (BMEF_VISIBLE) als Ziel ohne Alpha, sonst wie graphics.library.

**0.58 -- Composite: Vertex-Arrays, DestAlpha, gefiltert mit Maske; RadeonInfo englisch.**
Test 0.57 (MACE, OS4Depot game/shmup/mace_demo.lha, „compositing capable
gfx-card“): im Menü statt Grafiken einfarbige Balken; Log: „composite:
software fallback (vertex array)“, am Ende rund 2 Millionen Aufrufe „left
to graphics.library“, dazu „destination alpha“ und „filtered scaling with
mask / colour modulation“.  SDL2s Compositing-Renderer (AmigaPorts/SDL,
render/amigaos4) zeichnet Texturen als Vertex-Arrays (x, y, s, t, w je
Ecke, s/t in Quellpixeln, Quads als zwei Dreiecke 0-1-2/2-3-0, DestAlpha
1.0, SrcFilter beim linearen Skalieren) mit COMPFLAG_HardwareOnly -- ein
SoftwareFallback zeichnet dort nichts.
Neu: Shader `composite_t` (tools/shaders/gen_composite_t.py, 48-Wort-
Parameterblock): affine Quellabbildung, Dreieck-Kantentest mit Top-Left-
Regel (kill, DB_SHADER_CONTROL KILL_ENABLE), nächster Nachbar oder
bilinear, Quell-Alphamaske, Volltonfarbe, Color1Modulate, SrcAlpha
(modulierend/override, auch bilinear), DestAlpha (Da * kd + kdb).  Im
Emulator (test/test_compt.py) 56320 Pixel aus 220 zufälligen Fällen gleich
der Referenz, eine geteilte Quad-Kante deckt jedes Pixel genau einmal.
Selbsttest beim Start (6: Src_Over über die Abbildung, 7: Dreieck mit
Volltonfarbe, Pixel für Pixel gegen die Kantenformel); schlägt er fehl,
bleibt alles wie in 0.57.  rchip_accel.c: Vertex-Arrays (nur Format
COMPVF_STW0_Present, w = 1, ohne Scale/Offset-Tags): zwei Dreiecke, die
ein achsenparalleles Rechteck mit einer Abbildung bilden, werden ein
Rechteck ohne Kantentest; sonst Begrenzungsrechteck mit Kantentest;
Clip an DestX/Y/Width/Height; Blöcke in 32er-Gruppen in den
Staging-Bereich, dann die Draws.  DestAlpha 1.0 ohne Override wird als
„keine Änderung“ übernommen, andere Werte gehen über composite_t, ebenso
gefiltertes Skalieren mit Maske/Volltonfarbe/Modulation und mit
SrcAlphaOverride (der bilineare Shader multiplizierte nur, bei Override
kam bisher 0 heraus -- der Aufruf wurde abgelehnt).  Statistik: „…
vertex arrays“.  Weiter Fallback: Ziel-Alphamasken, Vertex-Arrays mit
w != 1 oder zweiten Texturkoordinaten.
Tiling: radeon_probe meldete „11 of 32 equal“; die Vergleichstabelle war
die von amdgpu (gfx_v6_0), radeon.chip schreibt die von Linux radeon
(si.c, dieselbe Funktion), RadeonHD.chip dieselbe.  Die Werte im
Probe-Log 0.57 sind alle 32 gleich der radeon-Tabelle; es fehlte kein
Register.  radeon_report_tiles.inc jetzt aus si_tiling_mode_table_init()
erzeugt.  FirmwareInfo v2.x hat keine ASIC-Maximaltakte (dort stehen
ulBinaryAlteredInfo und ulDefaultDispEngineClkFreq = 600 MHz, bisher als
„ASIC max. Speichertakt“ gezeigt): nur noch aus v1.x.  RadeonInfo 0.58:
englisch, Detailangaben der Takt-Seite in einer eigenen zweispaltigen Liste.

**0.57 -- Infoblock für Werkzeuge, erster Entwurf RadeonInfo (ReAction).**
radeon.chip legt am Ende von InitCard einen Block als Exec-„named memory“
an: Namensraum `resident`, Name `radeon.chip.info`, Aufbau in
`include/rchip/rchip_info.h` (Magic, Version, Größe). Inhalt: PCI-IDs und
Subsystem, PCI-Adresse, Chip/Familie, Funktionen (Modi, DMA, 3D, 2D über 3D,
GART, RM, VBIOS für Mesa veröffentlicht), VBIOS-Name wie Linux ihn als
„ATOM BIOS:“ ausgibt und die ganze Meldungszeile, VBIOS-Größe, VRAM-Größe,
Apertur, Picasso96-Speicher, Speichertyp (MC_SEQ_MISC0 31:28 wie amdgpu
gmc_v6_0: 5 GDDR5, 0xB DDR3, 6 HBM), Busbreite, PCIe-Verbindung beim Start,
Register-BAR, GART/GTT/RM-VRAM-Größen; Takte und Spannungen genau so, wie
`radeon_atom_raise_clocks` sie gelesen und gesetzt hat (neu:
`struct radeon_clk_info` in RadeonState: Boot-, Maximal- und
PowerPlay-Werte, eingestellter Takt, gesetzte VDDC/VDDCI, Leckstrom-
Spannungen, Flags). Live-Teil: RM-Kontexte, Puffer, belegtes GTT/VRAM,
abgelehnte Anforderungen, ausgeführte Befehlspuffer (bei jeder Änderung im
RM aktualisiert) und der Bildschirmmodus (bei jedem Moduswechsel).
`src/tools/radeon_info_gui.c` → `RadeonInfo` (make … info, im Build-Skript
mit gebaut): ReAction-Fenster mit Reitern Grafikkarte, Takt & Spannung,
Sensoren, Speicher & Mesa, Anzeige. Sensoren liest es selbst, nur lesend,
aus den Registern: GPU-Takt (SPLL, Formel von radeon_golden.c), Temperatur
(Linux si_get_temperature), Lüfter-PWM in Prozent (Linux
si_fan_ctrl_get_fan_speed_percent, CG_THERMAL_STATUS 0x704/CG_FDO_CTRL1),
Auslastung (GRBM_STATUS GUI_ACTIVE, 20 Proben pro Sekunde). Der
Speichertakt wird nicht aus dem MPLL dekodiert (Formel nicht für jede
Einstellung belegt), sondern ist der Wert für SetMemoryClock; ohne DPM
ändert er sich danach nicht. radeon_report.c: Speichertyp 6 hieß fälschlich
DDR3 (DDR3 ist 0xB, 6 ist HBM).

**0.56 -- GART 1 GB wie Linux radeon, GTT-Fehlschläge im Log.**
Test 0.55: Half-Life (xash3d, Mesa) meldet mehrfach `radeonsi: error:
si_texture.c:2333 si_texture_transfer_map - failed to create temporary
texture to hold untiled copy`; das große Menülogo ist Datenmüll, die
kleinen Schriften stimmen. yquake2 Remaster: Menügrafiken und HUD-Symbole
Rauschen bzw. Teile fremder Texturen, mit den id1-Daten in Ordnung; der
normale yquake2-Port ist korrekt. Ursache: Mesa legt für das Beschreiben
einer Textur im unsichtbaren VRAM einen Zwischenpuffer im GTT an; den hat
die RM-Resource verweigert, die Textur behält den alten VRAM-Inhalt. Der
GTT-Heap war nur 31 MB groß (64 MB GART minus 33 MB Zeichenfenster),
musste zusammenhängend sein und lehnte jede Ausrichtung über 64 KB ab;
Fehlschläge wurden nur gezählt.
Jetzt: GART 1 GB (262144 Seiten) wie Linux radeon für RV770 und neuer
(`radeon_gart_size` 1024), GTT-Heap 991 MB Adressraum; belegt wird nur, was
Mesa wirklich anfordert (gesperrter Hauptspeicher -- AmigaOS kann ihn nicht
auslagern, die echte Grenze ist der freie Speicher). Seitentabelle 2 MB im
reservierten Block (0x300000; der Block wächst von 3 auf 5 MB, Picasso96
hat 2 MB weniger); eine Tabelle an der alten Stelle wird beim Start wie
bisher abgeschaltet. GART- und VRAM-Heap mit derselben Freibereichsliste
(Ausrichtung auf die GPU-Adresse, beliebige Ausrichtung). Schlägt eine
Anforderung fehl, wartet die Resource auf die GPU, gibt verzögert
freigegebene Puffer zurück und versucht es noch einmal. Jeder Fehlschlag
steht im Log (die ersten 16, dann jeder 256.): `rm: AllocBuffer … refused
(#n): Grund; GTT … free, VRAM … free, …`; beim Schließen eines Kontexts
GTT/VRAM in Gebrauch und die Zahl der Fehlschläge. Readme: Unterstützung
in zwei Stufen (Bild für HD 5000 bis Sea Islands; Beschleunigung, GART und
Mesa nur Southern Islands).

**0.55 -- VBIOS als „named memory“ für mesa.library.**
Test 0.54: kein Mesa-Programm startet, `radeon_gpu_info` meldet
„device-facts status=NAMED_MEMORY_UNAVAILABLE (29)“; im Log öffnet und
schließt mesa.library den Kontext sofort wieder. Ursache (Disassembly
mesa.library 0x01016094): mesa.library liest das VBIOS nicht über die
Resource, sondern selbst aus Exec-„named memory“: Namensraum `resident`,
Name `AtomBIOS:<bus>.<dev>,<fn>` (PCI-Adresse der Karte), Inhalt ULONG Länge
+ ROM-Abbild; geprüft werden 55 AA, PCIR Hersteller/Gerät/Klasse,
Abbildlänge, ATOM-Kopf und Subsystem-IDs gegen den PCI-Konfigurationsraum.
RadeonHD.chip 3.7 legt genau diesen Block an (0x0102D898:
`GetAddress`, `AllocNamedMemoryTags(Länge+4, "resident", Name,
ANMT_CheckSum, TRUE)`, `UpdateNamedMemory`). radeon.chip macht das jetzt
auch, beim Eintragen der RM-Resource, mit dem von der Karte gelesenen
VBIOS. Log: `rm: VBIOS published for mesa.library as named memory
resident/AtomBIOS:…`. Probe Stufe 0 prüft den Block wie mesa.library
(„AtomBIOS named memory … ok for mesa.library“).
Auf der Hardware noch nicht getestet. Was mesa.library danach noch selbst
prüft (Register über die PCI-BARs, GRBM/SMC-Index), kann erst der nächste
Lauf zeigen.

**0.54 -- Takte und Spannungen aus dem VBIOS wie unter Linux/Windows.**
Befund (AIDA64-Registerauszug unter Windows im Leerlauf, 150/300 MHz): die
Speicher-PLL-Register von Windows im Leerlauf (`MPLL_FUNC_CNTL` 0xC4180800,
`_1` 0x005871C1, AD 2, DQ 0x12, `MCLK_PWRMGT_CNTL` 0x010003C3) sind genau die,
die radeon.chip bis 0.53 hatte -- der Speicher lief immer mit dem Boot-Takt
150 MHz (AIDA: 18,8 statt 179 GB/s). Darum waren große Kopien langsamer als
unter RadeonHD.chip. Ursache: der Mikrocode des Speicher-Sequencers fehlte.
Linux (`si_mc_load_microcode`) und RadeonHD.chip laden ihn, wenn der Sequencer
nicht läuft; RadeonHD.chip enthält denselben Code (Pitcairn 7775 Dwords, 36
Registerpaare) und setzt ohne ihn keine Takte („Cannot set up default
voltages and clocks because the MC microcode hasn't been loaded“). Ohne ihn
ändert die SetMemoryClock-Tabelle nichts (Logs 0.38 bis 0.53).
Neu, in dieser Reihenfolge (`radeon_atom_raise_clocks`, jetzt nach dem
Einblenden des VRAM-Fensters):
(1) `MC_SEQ_PMG_PG_HWCNTL` auf den Linux-Goldwert, dann der Sequencer-
Mikrocode aus linux-firmware (`firmware/radeon/<chip>_mc.bin`, AMD-Lizenz),
nur wenn der Sequencer nicht läuft, mit Warten auf das Training beider Kanäle.
(2) Spannungen: Die PowerPlay-Stufen geben VDDC als 0xFF01/0xFF02 an -- das
sind keine Millivolt (das alte Log zeigte „65282 mV“), sondern virtuelle
IDs, deren echter Wert vom Leckstrom des Chips abhängt (GPU-Z: ASIC-Qualität).
Der echte Wert kommt wie unter Linux (`si_get_leakage_vddc`) aus der
SetVoltage-Tabelle v1.3 mit ATOM_GET_VOLTAGE_LEVEL; das Log zeigt jetzt
„VDDC id 0xFF02 = … mV“ und die Stufen mit echten Spannungen.
(3) Ziel ist die PowerPlay-Leistungsstufe (höchster Chiptakt; hier
1070/1400 MHz, was Windows unter Last fährt und GPU-Z als Default Clock
zeigt): erst VDDC (echte mV), dann VDDCI, dann der Chiptakt in Stufen, dann
der Speichertakt -- die Reihenfolge von RadeonHD.chip. Ohne echte VDDC
(Tabelle zu alt, ID nicht auflösbar, außerhalb 800..1300 mV) bleibt der
Chiptakt bei 850 MHz wie bisher (0.38: 1070 MHz mit Boot-Spannung ließ den CP
nicht starten).
(4) Speichertakt geprüft: PLL muss sich ändern und ein Schreib-/Lesetest in
den obersten 64 KB des Kartenspeichers muss stimmen, sonst zurück auf den
Boot-Takt.
Sicherheitsnetz: startet der CP beim PowerPlay-Takt nicht (Ringtest), geht
`rchip_gfx_init` auf 850 MHz zurück und versucht es noch einmal.
Probe (`--hw`): Speichertakt jetzt ausgerechnet (Referenz × CLKF /
(8 × YCLK_POST_DIV); ergibt aus den Boot-Registern 150 MHz wie Windows) und
Zustand des Sequencers (läuft / läuft nicht).
Enthält die Korrektur aus 0.53. Auf der Hardware noch nicht getestet.

**0.53 -- Kommandopuffer von mesa.library laufen jetzt wirklich.**
Probe 0.52 unter radeon.chip: Resource, Kontext, Heaps, Sichten,
TrackBitMap, IB-Adressen alles wie erwartet (GTT 0xF4821xxxxx, VRAM-Heap ab
0xF410000000, Workbench 0xF400000000), aber „GPU wrote: 0xdeadbeef NOTHING
WRITTEN“, während derselbe Test unter RadeonHD.chip „OK“ zeigt. Ursache:
INDIRECT_BUFFER mit Opcode 0x3F (CIK) statt 0x32. Linux radeon (`sid.h`)
und RadeonHD.chip nehmen auf SI 0x32; die SI-Microcode übersprang das
Paket, der Fence dahinter lief durch -- der Kommandopuffer wurde nie
ausgeführt. Jetzt 0x32.
Probe Stufe 0: der Testpuffer schreibt jetzt drei Werte -- in den GTT-Puffer
wie mesa.library (Speicher direkt), in den GTT-Puffer über GRBM (wie Linux
seinen Lesezeiger) und in eine kleine Bitmap im Kartenspeicher (per
TrackBitMap, von der CPU zurückgelesen). Damit ist bei einem Fehler sofort
zu sehen, ob der Puffer nicht lief oder nur der Weg in den Hauptspeicher
fehlt.
Auf der Hardware noch nicht getestet.

**0.52 -- `RadeonHD_RM.resource` im Treiber: Schnittstelle für kas1es mesa.library (3D).**
Neu `src/rchip/rchip_rm.c`. radeon.chip trägt beim Start (nach GART und
2D-Selbsttest) die Exec-Resource `RadeonHD_RM.resource` mit API v1 ein --
genau die Schnittstelle, über die mesa.library (radeonsi + ACO) bei
RadeonHD.chip 3.7 läuft. Aufbau und Aufrufe aus der Disassembly von
mesa.library und RadeonHD.chip 3.7, bestätigt durch Probe-Stufe 0 unter
RadeonHD.chip (Tabelle in `docs/RM_API.md`). mesa.library bleibt
unverändert. Ist schon eine `RadeonHD_RM.resource` da (RadeonHD.chip
zusätzlich aktiv), wird keine zweite eingetragen.
Umgesetzt: Resource (+16 Version 1, +20/+24 Kontext öffnen, +28 schließen),
Kontext +16 API 1, +20 Chipsatz (RadeonHD-Nummern: 63 Tahiti, 64 Pitcairn,
65 Verde, 66 Oland, 67 Hainan), +28/+32/+36/+40 Kommandopuffer (32 KB im GTT,
werden nach ihrem Fence wiederverwendet), +44 bis +56 Leerlauf/Fences,
+60/+64 CP-Sperre, +68/+72 Puffer, +76/+80 CPU-/GPU-Sichten,
+92/+96 Bitmap als Renderziel, +120 Kartenname. Die Kopierfunktionen
+104/+108 melden Fehler (in mesa.librarys v1-Pfad kein Aufruf gefunden).
Speicher wie bei RadeonHD.chip nach den Flags verteilt: Heap 4 = VRAM hinter
dem CPU-Fenster (bei 2 GB Karte ca. 1,75 GB, nur GPU -- Picasso96 merkt nichts
davon), Heap 2 = GTT (gesperrter Hauptspeicher dauerhaft im GART, Seiten
8448..16383 = 31 MB; das Fenster der 2D-Aufrufe ist jetzt auf die Seiten
darunter begrenzt, 33 MB, mehr als die 2×16 MB, die es braucht), Heap 1 =
Hauptspeicher nur für die CPU. Heap 3 (CPU-sichtbares VRAM) gibt es nicht,
er ginge Picasso96 ab; die Vorzugslisten fallen auf 2 bzw. 4.
Ein Kommandopuffer von mesa.library läuft über denselben Ring wie das 2D:
volle Barriere, INDIRECT_BUFFER (Swap-Bit wie RadeonHD.chip), danach der
2D-Grundzustand neu (plus Stream-out, Vertex-Zähler, Alpha-to-Mask, EQAA,
NaN-Behandlung auf 0), alle 2D-Zustandscaches verworfen, Fence. Sperren:
Ring unter dem 2D-Mutex, RM-Daten unter eigener Semaphore, LockCP eine
eigene Semaphore. Freigegebene Puffer werden erst nach dem letzten Fence
zurückgegeben. Log: `rm: RadeonHD_RM.resource added ...`, beim Öffnen und
Schließen eines Kontexts je eine Zeile.
Probe Stufe 0 macht jetzt zusätzlich alle Aufrufe, die mesa.library im
Betrieb macht (unter beiden Treibern gleich, zum Zeilenvergleich): Chipsatz,
Kartenname, LockCP, AllocBuffer mit mesas Flags 17/20/97/276 samt Heap und
Sichten, TrackBitMap auf der Workbench, GetIB, ein Kommandopuffer mit
WRITE_DATA 0x12345678 in den GTT-Puffer (Rücklesen über die CPU-Sicht,
Warten per IsDone höchstens 2 s, kann also nicht hängen), FreeIB, Leerlauf,
FreeBuffer.
Auf der Hardware noch nicht getestet: alles in diesem Eintrag. Erster Test:
Probe Stufe 0 unter radeon.chip („GPU wrote ... OK“), danach ein
Mesa-Programm.

**0.51 -- Hauptspeicher-Bitmaps zuerst graphics.library überlassen, CP-DMA-Messung realistischer.**
Messung 0.50: Volltonfarbe und Farbe durch Maske laufen auf der Karte (Probe
„solid colour ok“, „colour + mask ok“; Farbe durch 8-Bit-Maske 512² 208 µs statt
128 ms Software, Genauigkeit wie die übrigen Operatoren), CP DMA wird nicht mehr
benutzt (Diag: 3D 134/138 µs gegen CP DMA 452/551 µs).
(1) Die Vermutung aus 0.50 stimmt: Die Probe zeigt die Hauptspeicher-Bitmap nach
dem ersten BltBitMap „on board: yes“ (unter beiden Treibern), RAM->RTG dann 23 µs.
In 0.49 lief zuerst das Composite über das GART, danach blieb die Bitmap im
Hauptspeicher und jedes BltBitMap damit lief auf der CPU (1229 µs). Jetzt gibt
Composite eine Hauptspeicher-Bitmap beim ersten Mal an graphics.library zurück
(SoftwareFallback, dann verschiebt graphics.library sie, wie bei RadeonHD.chip).
Kommt dieselbe Bitmap trotzdem wieder aus dem Hauptspeicher, schaltet der Treiber
auf „direkt über das GART“ um (Log: `graphics.library keeps bitmaps in main memory`),
damit nicht jede neue Bitmap einmal in Software läuft.
(2) Rückschritt in 0.50: Probe-BltBitMap 512² (zwei getrennte 512er-Bitmaps,
Zeilen am Stück) 132 µs statt 108/111 µs (0.48/0.49 mit CP DMA). Der Diag maß CP DMA
nur mit Quelle und Ziel genau 1 MB auseinander (452 µs) -- zwischen echten Bitmaps
war CP DMA viermal so schnell. Jetzt misst der Diag je Weg vier Abstände (1 MB und
2 MB, dazu +256/+1536 Byte) mit je 8 Kopien und entscheidet nach der Summe.
Welcher Weg dann gewählt wird, zeigt erst das Log.
Probe: die Maske in der Composite-Matrix ist jetzt so groß wie die Quelle (512²);
mit 128² meldeten beide Treiber `Incompatible`.
Probe Stufe 0 (neu, Vorbereitung 3D über Mesa): kas1es mesa.library spricht nicht
über Warp3D Nova, sondern über `RadeonHD_RM.resource` / `RadeonRX_RM.resource` mit
dem Kartentreiber (Details und Disassembly-Befunde in `docs/RM_API.md`). Stufe 0
öffnet die Resource, macht genau die ersten Aufrufe von mesa.library (Version,
Kontext auf der Workbench-Bitmap öffnen, Kontext-API-Version, schließen) und gibt
jedes Wort von Resource und Kontext aus; Zeiger in den Treibercode werden als
Adresse in RadeonHD.chip 3.7 umgerechnet. Ein Lauf unter RadeonHD.chip liefert damit
die vollständige Zuordnung Kontext-Offset -> RadeonHD-Funktion. radeon.chip selbst
bietet die Resource noch nicht an.

**0.50 -- Volltonfarbe erkannt, CP-DMA nur wo gemessen schneller, Probe-Maske CLUT.**
Messung 0.49: Selbsttest „alpha mask ok“, GfxBench2D CompositeSrcMask läuft jetzt
auf der Karte (512² 705 MPixel/s; vorher „not supported“), Pitch-Reihe ok.
Drei Befunde:
(1) Volltonfarbe kam nie an („no source or destination bitmap“, auch RadeonHD.chip
meldet SoftwareFallback): graphics.library 54.256 ersetzt `COMPSRC_SOLIDCOLOR`
vor dem Aufruf durch eine 1x1-ARGB32-Ersatzbitmap im Hauptspeicher (ohne
BitMapExtra) und hängt `COMPTAG_Private2` = ursprünglicher Zeiger (1) vor die Tags
(Disassembly ab 0x100c808). Der Treiber erkennt die Volltonfarbe jetzt an diesem
Tag; die Farbe kommt aus `COMPTAG_Color0` bzw. den Komponenten-Tags.
(2) GfxBench2D BltBitMap 512² blieb in 0.43/0.48/0.49 bei ~492 MPixel/s (≈ 507 µs
für 1 MB = die CP-DMA-Rate aus dem Diag, 2133 MB/s), 256² dagegen 1085 MPixel/s.
Ab 384 KB lief jede Kopie über CP DMA (Entscheidung aus 0.42, als die 3D-Kopie noch
184 µs brauchte); heute ist die 3D-/Compute-Kopie ~4x schneller (Diag 8000 gegen
2133 MB/s). Jetzt misst der Diag beim Start beide Wege für zwei Lagen (Zeilen am
Stück, Pitch = Zeile; Zeilen in 4096-Byte-Pitch wie ein Fenster auf dem Schirm)
und nimmt CP DMA nur für die Lage, in der es gewinnt
(`diag: copy 512x512x32, ...: 3D engine N us, CP DMA M us -> ...`). Das gilt auch
für überlappende Kopien (dann Scratch-Bänder auf der 3D-Einheit).
(3) BltBitMap RAM->RTG/RTG->RAM 128² 1229 µs (0.43: 36 µs, RadeonHD 28 µs): keine
Treiberkopie (der GART-Weg ist seit 0.49 aus), sondern die CPU-Kopie von
graphics.library. Vermutung: graphics.library verschiebt eine Hauptspeicher-Bitmap
selbst in den Kartenspeicher, wenn der Treiber sie nicht annimmt -- RadeonHD.chip
zeigt Composite RAM->Karte genauso schnell wie Karte->Karte. Seit 0.46 nimmt
radeon.chip solche Bitmaps über das GART an, die Bitmap bleibt dann im Hauptspeicher.
Nicht bewiesen; die Probe misst deshalb die RAM-Blits jetzt auch *vor* den
Composite-Tests und zeigt jeweils, ob die Bitmap auf der Karte liegt.
Probe: Maskenbitmap jetzt `PIXF_CLUT` (graphics.library nimmt als Maske nur CLUT und
32 Bit, ALPHA8 ergab `Incompatible`).

**0.49 -- GART-Kopien wieder aus, Composite mit Alphamaske/Volltonfarbe, CP-DMA-Kopie ohne Pauschalbarriere.**
Composite (Slot 50) nimmt jetzt auch `COMPTAG_SrcAlphaMask` (8 Bit CLUT/ALPHA8
oder Alphabyte einer 32-Bit-Bitmap, Lage über `COMPTAG_SrcAlphaX/Y`, ersetzt das
Quellalpha), `COMPSRC_SOLIDCOLOR` mit `COMPTAG_Color0` (auch die Festkomma-Tags
pro Komponente) und `COMPFLAG_Color1Modulate` (Quelle mal `COMPTAG_Color1`).
Das ist GfxBench2D „CompositeSrcMask“ bzw. Kantenglättung von Text. Neuer
Pixel-Shader `tools/shaders/composite_m.s` (nur nearest): holt seine 36 Parameter
per `s_load` aus einem Block im Staging-Bereich, rechnet `T = Texel*mul + add`,
`a = Maske` (bei Maske), dann wie die anderen Composite-Shader vormultipliziert
mit allen 15 Operatoren. Maske im Hauptspeicher (Glyphenbitmaps) wird von der CPU
in den Staging-Bereich kopiert (bis 384 KB), im VRAM direkt gelesen. Neuer
Selbsttest 5 beim Start (Farbe durch 8-Bit-Maske, Src_Over); schlägt er fehl,
gehen nur diese Fälle an graphics.library. Weiter an die Software: Zielmaske,
`COMPTAG_DestAlpha`, `DestAlphaOverride`, Vertex-Arrays, gefilterte Skalierung
zusammen mit Maske/Modulation. Geprüft: Shader im Emulator gegen Referenz (630
Fälle: 15 Operatoren, Farbe/Bitmap, 8/32-Bit-Maske, Modulation, Zielalpha,
SrcAlpha), Kompilierung ohne Warnungen; auf der Karte noch nicht.
BltBitMap über CP-DMA (512²: 108 µs gegen 92 µs beim alten Treiber) setzte bisher
vor *jeder* Kopie eine volle Barriere (PS-Flush, alle Caches) und danach noch eine
erzwungene für die nächste Operation. Jetzt wie Füllen/Compute bereichsbasiert:
Barriere nur, wenn die Quelle vorher beschrieben oder das Ziel von früheren
Operationen gelesen/beschrieben wurde; das Ziel wird wie bei Compute gemerkt, so
dass wer es danach liest/schreibt eine Barriere mit Cache-Invalidierung bekommt.
Ob das die 16 µs bringt, zeigt erst die Messung. `radeon_probe --gfx`: Stufe 1
zeigt Varianten „alpha mask“, „colour + mask“, „solid colour“, „Color1Modulate“,
Stufe 2 misst Farbe durch Maske, Stufe 4 vergleicht die drei neuen Fälle mit der
Software. Bisheriger Text zu 0.49: Messung 0.48 (`radeon_probe --all`) gegen
RadeonHD.chip: Composite 32²/128²/512² 21/51/225 µs (alt 55/57/358), RectFill
16²/128²/512² 5/18/67 µs (alt 22/22/87), BltBitMap 16²/128²/512² 9/23/108 µs
(alt 29/28/92), Composite-Genauigkeit wie beim alten Treiber (Vormultiplikation
stimmt), Pitch-Reihe 144 Fälle ok. Rückschritt: BltBitMap RAM->RTG und RTG->RAM
128² 1048 µs (0.43: 36 µs, alt 28 µs) -- der 0.46 eingebaute Weg über das GART
(StartDMA, Cache zurückschreiben, Abbilden, Warten bei jedem Aufruf) ist langsamer
als der von graphics.library. `gart_copy` ist deshalb abgeschaltet
(`RCHIP_GART_COPY 0`), alles andere unverändert. Der Fence im Hauptspeicher ging
auch in 0.48 gleich beim Start verloren (Rückfall ins VRAM griff, die 3D-Einheit
lief die ganze Sitzung weiter).

**0.48 -- Fence im Hauptspeicher: Rückfall, wenn ein Schreibzugriff ausbleibt.**
Log 0.47: Start ohne Fehler (Composite-Selbsttest, Pitch-Reihe 312/120/60 Fälle ok,
GART-Selbsttest bestanden; Compute für Füllen ab 128² und Kopieren 512x256
gewählt; Füllrate 3355 MPixel/s). Nach einigen Minuten Workbench aber
`gfx: sync did not finish (fence 0x000119E1, want 72162 = 0x119E2, rptr = wptr,
GRBM_STATUS idle)`: die GPU war fertig, nur der letzte Fence-Wert war im
Hauptspeicher nicht angekommen. Folge in 0.47: 3D-Einheit aus, alles weitere
über DMA-Einheit und CPU (langsame Workbench; die danach gelaufene Probe zeigt
deshalb Composite nur noch als SoftwareFallback und die schlechteren 2D-Raten --
sie gilt nicht als Messung von 0.47). Ursache des verlorenen Schreibens ist
nicht geklärt (Kandidaten: Weg EOP -> GART -> vfio). 0.48: Kommt der Fence im
Hauptspeicher 20 ms lang nicht weiter, obwohl der Ring leer und die GPU idle
ist, geht der Fence dauerhaft zurück ins VRAM (wie bis 0.45), ein neuer Fence
dort (schreibt auch die Caches noch einmal zurück) wird abgewartet, und die
Zeichnung läuft auf der 3D-Einheit weiter. Log: `gfx: fence in main memory not
written ... -- fence back in VRAM`, in der Statistik `step 5 ... fence in main
memory lost`. GART selbst (Composite/Kopien mit Hauptspeicher) bleibt an; ihre
Aufrufe warten über denselben Fence.

**0.47 -- Abgleich mit dem Picasso96-Entwicklerpaket (Picasso96Develop, CirrusGD5434.chip.asm, boardinfo.h) und der iComp-Wiki „P96 Driver Development“.**
- *BoardInfo-Slots:* Die 68-Einträge-Tabelle von Picasso96 hat dieselbe Reihenfolge
  wie unsere aus graphics.library ermittelte; die bisher unbekannten Slots heißen dort
  21/22 ScrollPlanar(+Default), 23/24 UpdatePlanar(+Default), 43/44 EnableSoftSprite,
  45 AllocCardMemAbs, 46 SetSplitPosition, 47 ReInitMemory, 48 GetCompatibleDACFormats,
  49 CoerceMode, 50 Reserved3Default (unter AmigaOS 4: Composite), 51/52 WriteYUVRect,
  57 GetFeatureAttrs, 65–67 Create/Set/DeleteFeature. Template-, Pattern- und
  Line-Struktur stimmen mit unseren überein. graphics.library 54.256 ruft Slot 45/46/47/48
  nie auf (keine Ladebefehle im Code), deshalb bleibt AllocCardMemAbs leer.
- *COMPLEMENT und InvertRect:* Picasso96 XOR-t nur die Farbbits (A8R8G8B8/A8B8G8R8
  `$00ffffff`, R8G8B8A8/B8G8R8A8 `$ffffff00`, R5G5B5 `$7fff`, PC-Varianten `$ff7f`,
  8 Bit: die Ebenenmaske). radeon.chip invertierte bisher das ganze Pixel samt
  Alpha-Byte (ROP NOT D) -- mit Compositing (Ziel-Alpha) falsch. Jetzt XOR mit der
  Farbmaske (ROP S xor D). Template: COMPLEMENT immer nur auf gesetzten Bits („always
  jam1“); Pattern mit JAM2|COMPLEMENT: die ganze Fläche (beide Stifte = Farbmaske),
  wie im Cirrus-Treiber. INVERSVID kehrt vorher die Bits um.
- *Mauszeiger:* `SetSpritePosition` bekommt Bitmap-Koordinaten; der Zeiger sitzt bei
  `x - bi->XOffset`, `y - bi->YOffset` (Wiki, Cirrus-Treiber). Ohne Panning ist beides
  0, mit Panning (Bildschirm größer als die Anzeige) lag der Zeiger bisher daneben.
- Muster: Pattern-Zeile = (YOffset + Zeile im Rechteck) mod Höhe, Spalte =
  (XOffset + Spalte im Rechteck) mod 16; Template-Bit = XOffset + Spalte im
  Rechteck -- so rechnete radeon.chip schon (Cirrus-Treiber bestätigt das).

**0.46 -- GART: Composite mit Hauptspeicher, GPU-Kopien von/zu Hauptspeicher, Fence im Hauptspeicher.**
Neu: `src/radeon/radeon_si_gart.c` (Hardware) und `src/rchip/rchip_gart.c`.
Registerfolge wie Linux amdgpu `gmc_v6_0_gart_enable()`/`gmc_v6_0_mc_program()`
(Datei `amd/amdgpu/gmc_v6_0.c` aus dem mitgegebenen Linux-Treiber): System-
Aperture = VRAM (alles außerhalb des GART-Bereichs geht unübersetzt durch,
Bildquelle und Ringe bleiben, wo sie sind), L2/L1-TLB, VM-Kontext 0 mit
flacher Seitentabelle (64-Bit-Einträge, valid/system/snooped/read/write),
Kontexte 1–15 aus. GART-Fenster 64 MB direkt hinter dem VRAM im MC-Adressraum
(Testkarte: 0xF480000000), Seitentabelle 128 KB und eine Dummy-Seite im
reservierten VRAM-Block (jetzt 3 MB statt 2 MB). Alle geänderten Register werden
vorher gelesen; jeder Fehlschlag stellt sie wieder her. Ein beim Warmstart noch
eingeschaltetes GART eines früheren Laufs wird beim Start abgeschaltet, ein
Reset-Callback schaltet es beim Neustart ab.
Hauptspeicher: AmigaOS `StartDMA()`/`GetDMAList()` liefern die Busadressen und
schreiben den Cache zurück, `EndDMA()` nach getaner Arbeit verwirft ihn.
Fence-/Testseite: 8 KB gesperrt, zusammenhängend, seitenausgerichtet.
Selbsttest beim Start: (1) CP DMA Hauptspeicher -> VRAM, (2) VRAM ->
Hauptspeicher, (3) Fence der 3D-Einheit in den Hauptspeicher. Besteht alles,
liegt der Fence ab da im Hauptspeicher: Warten liest nicht mehr das VRAM
(10 MB/s für die CPU) und braucht kein HDP-Invalidate mehr. Sonst GART wieder
aus, alles wie 0.45. Log: `gart: on, GPU ...`, `gart: self-test passed ...`
bzw. die Testnummer, die fehlschlug.
Benutzt wird es für:
- *Composite mit Bitmaps im Hauptspeicher* (Quelle und/oder Ziel): die
  Bitmap wird für den Aufruf ins Fenster gelegt, der Aufruf wartet auf die
  GPU. Ziel im Hauptspeicher nur, wenn es 256-Byte-ausgerichtet ist (Farbpuffer);
  sonst wie bisher graphics.library.
- *Kopieren mit einer Seite im Hauptspeicher* (BlitRectNoMaskComplete, ROP
  Kopie): CP DMA über das GART (ganze Dwords), sonst die 3D-Einheit, wenn
  das Ziel im VRAM liegt. Das ist das GPU-Rücklesen VRAM -> Hauptspeicher;
  die CPU liest dabei kein VRAM.
Statistik: `stats: main memory over the GART: N calls, M refused`.
`radeon_probe --gfx`: Stufe 2 misst Composite auch Hauptspeicher -> Karte,
Stufe 4 vergleicht zusätzlich mit Quelle bzw. Ziel im Hauptspeicher;
`--hw`/`--all` zeigen in „GART (VM context 0)“, ob es an ist. Hinweis:
Picasso96 verschiebt Bitmaps aus dem Hauptspeicher bei Gebrauch auch selbst
auf die Karte; ob ein Aufruf wirklich über das GART lief, zeigt die
`stats:`-Zeile.
Ungeprüft auf der Karte: insbesondere, ob QEMU/vfio die Busadressen aus
`GetDMAList()` 1:1 an die Karte durchreicht -- genau das prüfen die
Selbsttests, bevor irgendetwas das GART benutzt.

**0.45 -- 2D korrekt und schnell: Vormultiplikation, Pitch-Reihe, Compute-Fill/-Copy.**
Grundlage: `radeon_probe --all` 0.43 unter beiden Treibern.

*Vormultiplikation.* Stufe 4 (Genauigkeit gegen graphics.librarys Software)
zeigte bei radeon.chip „DIFFERENT“ in allen Kanälen außer Alpha, beim alten
Treiber höchstens 2–5 je Byte. Das Muster verrät die Rechnung von
graphics.library: Bei `Dest` sind genau die 64 Pixel mit Ziel-Alpha 255
gleich, die größte Abweichung ist der volle Farbwert bei Alpha 0 – die
Software schreibt `D * Da`; bei `Src` entsprechend `S * Sa`. Quelle *und*
Ziel werden also vormultipliziert, das Ergebnis vormultipliziert
geschrieben. 0.41–0.43 multiplizierten nur die Quelle (und `Src` gar
nicht) und ließen `Dest` aus. Neu: beide Composite-Shader neu geschrieben
(`tools/shaders/composite_n.s`, `composite_b.s`, `prologue.inc`,
`dest_and_blend.inc`; gleiche User-SGPRs wie bisher, Bit 18 entfällt):
`S = (S.rgb·Sa, Sa)`, `D = (D.rgb·Da, Da)` (ohne Ziel-Alpha Da = 1, dann
bleibt D wie es ist), `out = comb(S·Fs, D·Fd)`, Summe geklemmt. `Dest` läuft
mit Ziel-Alpha über den Shader (sonst wie bisher nichts zu tun), bilinear
geht jetzt auch für `Src`. Alle 15 Operatoren, nächster Nachbar und
bilinear, mit und ohne Ziel-Alpha, wurden mit einem Interpreter des
Assembler-Texts gegen die vormultiplizierte Formel geprüft (0 Abweichung);
die Kodierung macht llvm-mc. Selbsttest: Test 2 erwartet jetzt `S·Sa`, neuer
Test 1b (`Dest_Over` auf halbtransparentes Ziel, Quelle Alpha 0 -> `D·Da`).

*Pitch-Reihe.* Beim Start prüft der Treiber Füllen und Kopieren jedes Wegs
für sich – Pixel-Shader, Compute, CP DMA – über Zeilenlängen 256/2048/7680
Bytes, 8/16/32 Bit, Breiten 1/3/16/17/64/65 und Startspalten 0/1/3 (Kopie
mit anderer Quellspalte), zwei Zeilen; die CPU vergleicht vier Zeilen Byte für
Byte samt Rand links und rechts. Ein falscher Weg wird abgeschaltet (Pixel-
Shader je Pixelgröße -> DMA-Einheit/CPU; Compute ganz; CP DMA ganz). Log:
`gfx: pitch series ... pixel shader N cases ok, compute N cases ok, CP DMA N
cases ok`, bei Fehlern das erste falsche Byte. CP DMA nimmt nur noch ganze
Dwords (Adresse, Zeilenlänge, Breite), weil nur das geprüft ist; andere Kopien
gehen an die 3D-Einheit. `radeon_probe --gfx` hat dazu Stufe 5: RectFillColor
und BltBitMap auf Bitmaps von 72/100/640/1920 Pixeln Breite (also mehreren
Zeilenlängen), gleiche Breiten/Startspalten, Rücklesen und Vergleich; dazu
BltBitMap und RectFill für 4², 8², 16², 32², 64² – das zeigt, ab welcher Größe
der Ausreißer Blit 16² (385 µs gegen 28 µs) beginnt.

*Compute-Fill/-Copy.* Füllen und Kopieren gibt es zusätzlich als Compute-
Shader (ein Dword je Thread, 64 Threads je Gruppe, Gruppe = 64 Dwords einer
Zeile; `tools/shaders/cs_fill.s`, `cs_copy.s`, mit dem Interpreter gegen
Zufallsdaten geprüft): kein Farbblock, kein Rasterizer, kein Vertex-Shader.
Nur ganze Dwords (bei 32 Bit immer), nur ROP 0xCC, nicht überlappend.
Benutzt wird Compute nur, wo es nach der Pitch-Reihe stimmt *und* beim Start
gemessen schneller war (mindestens 10 %), getrennt für Füllen/Kopieren und
drei Größenklassen (bis 64², bis 256², größer). Log: `gfx: fill 16x16: pixel
shader N us, compute M us -> ...`. Barrieren: Compute ist gegen den Farbblock
nicht geordnet; vor allem, was ein Dispatch geschrieben hat oder was ein
Dispatch schreiben will und der Farbblock noch schreibt, kommt eine Barriere
mit CS_PARTIAL_FLUSH, vor dem Fence ein Rückschreiben der Textur-Caches (wie
Linux `si_fence_ring_emit`).

*Barrieren nach Speicherbereichen.* Bisher kam vor jeder lesenden Operation
(Kopie, Composite) eine volle Barriere, wenn seit der letzten irgendetwas
gezeichnet wurde. Jetzt merkt sich der Treiber die geschriebenen und gelesenen
Bytebereiche seit der letzten Barriere (je 8) und setzt sie nur, wenn eine
Operation liest, was davor geschrieben wurde, oder schreibt, was davor gelesen
wurde. Wiederholte Kopien von A nach B (BltBitMap-Messung) brauchen keine mehr.
Statistik: `step 3 barrier ... compute fills/copies N`.

**0.43 -- Schwelle für CP-DMA-Kopien 384 KB.** Messung 0.42 (alles aus dem Log/`--gfx`):
Composite-Selbsttest Src_Over/Src+Skalierung/bilinear ok, alle 15 Operatoren
`--gfx` stage 1 ok (HardwareOnly), 4 Varianten ok; Composite 512² 220 µs;
diag CP DMA, alle vier Tests PASS (CP DMA 32 x 512² 6400 MB/s). Raten gegen alten
Treiber: Fill 16² 5 (22), 128² 24 (23), 512² 93 (86); Blit 512² 107 (92, vorher 184);
aber Blit 128² 88 (28; mit 3D vorher 34), RAM->RTG 128² 198 (28), RTG->RAM 183 (28),
Blit 16² 334 (27). Ursache der 128²-Verschlechterung: die Schwelle 64 KB schickte
128x128x32 (64 KB) auf CP DMA, das einen Fixanteil von ~85 µs hat (88 µs bei 64 KB,
107 µs bei 1 MB); die 3D-Kopie liegt bei 34 µs und steigt auf 184 µs. Kreuzungspunkt
~400 KB, daher jetzt 384 KB. Das RAM<->RTG-Staging (zweite Stufe ist eine GPU-Kopie
von 64 KB) hing an derselben Schwelle. Weiter offen und nicht geklärt: Blit 16²
(334 µs, schon 0.40: 204) -- Zeit wie CPU-Lesen aus dem VRAM (10 MB/s); und
RAM<->RTG der alte Treiber 28 µs. `--gfx` stage 4: unser Treiber meldet für 64x64
Bitmaps SoftwareFallback ("no source or destination bitmap in card memory": kleine
Bitmaps liegen im Hauptspeicher, die GPU kommt ohne GART nicht heran), der alte
Treiber rechnet sie; ebenso Composite mit Alpha-Maske (Software, nicht umgesetzt).

**0.42 -- Blit über CP DMA.** Messung 0.40: Blit 512² 184 µs gegen 93 µs des alten
Treibers, Fill 512² gleich (91 µs). Der alte Treiber kopiert nicht mit Shadern,
sondern mit dem PM4-Paket CP_DMA (0x41): eine Zeile je Paket, das letzte mit
CP_SYNC (Ghidra: FUN_01084878, Paket `0xc0044100`, 6 Dwords). Unser 3D-Kopieren
(Pixel-Shader mit Ladung, 4571 MB/s im diag) und die SDMA-Einheit (6400 MB/s) sind
langsamer. Neu: `radeon_si_gfx_cpcopy` (Zeile je Paket; ohne Lücken zwischen den
Zeilen ein Paket je MB), roh ohne Swap; überlappende Kopien in einer Bitmap in der
Reihenfolge, die nie eine noch zu lesende Quellzeile überschreibt; eine reine
Horizontalverschiebung (Zeile überlappt sich selbst) bleibt bei der 3D-Einheit.
Ab 64 KB je Kopie (ROP 0xCC) in `gfx_copy`; kleinere Kopien bleiben 3D. Danach
`need_barrier`, damit der nächste Zeichenbefehl die Textur-Caches ungültig macht.
Besteht einer der vier diag-Tests nicht, wird CP DMA für Kopien selbsttätig nicht
benutzt (`rc->cp_copy`), alles läuft dann wie 0.41 über die 3D-Einheit.
Kontrolle im Boot-Log: `diag: CP DMA copy, whole block / rectangle with offsets /
overlapping, moving down / up ... PASS`, `diag: CP DMA copy 32 x 512x512x32: ...`,
und `stats: ... CP DMA copy N`. `radeon_probe --gfx` zeigt die Blit-Zeiten
(Ziel Blit 512² ~93 µs). Hinweis zum Speichertakt: nach 0.40 lasen die MPLL-Register
unverändert, die Raten stiegen trotzdem ~3x; welche Größe wirklich wirkt, ist offen.

**0.41 -- Composite: Porter-Duff komplett im Shader.** Messung 0.40: Fills auf
Niveau des alten Treibers (Fill 512² 91 µs gleich, Fill 16² 5 µs statt 22), SCLK
849,999 MHz gleich. Der Speichertakt-PLL (MPLL) las nach dem Aufruf unverändert
(CLKF 88 / post_div 2 / VCO 1), obwohl die Raten stiegen: was genau (VDDCI 1025 mV
oder SetMemoryClock) die Beschleunigung brachte, ist nicht belegt. Composite-
Selbsttest Src_Over weiter FAILED: Pixel 1..3 hatten in allen Läufen ein falsches
B-Byte (0xA9, wechselt je Lauf) und falsches R/G bei alpha > 0; "Src mit Skalierung"
und "bilinear" (alpha = 1, Ziel-Faktor 0) bestanden. Gemeinsam ist den fehlenden
Fällen nur, dass die Farbeinheit (CB) das Ziel zum Blenden lesen muss. Änderung:
der Shader lädt das Ziel selbst (zweite typisierte Buffer-Ladung, V# aus den
User-SGPRs s13..s15, Byte-Auswahl je COMP_SWAP) und rechnet
`out = comb(S*Fs, D*Fd)` mit `F = k0 + kA*Sa + kD*Da` (alle 15 Operatoren, min/max für
Lighten/Darken); die CB schreibt nur noch (Blend ONE/ZERO, wie der bestehende Src-
Test). Die SGPR-Grenze (16) wird durch Packen eingehalten (Klammern 2x16 Bit,
Ziel-Basis/Pitch/Operator-Codes) und einen Skalar-Prolog, der sie nach s16.. entpackt.
Bilinear nutzt dasselbe (40 VGPRs), neuer Selbsttest 4 prüft bilinear mit alpha 0x80
gegen das Ziel. Ohne Ziel-Alpha liest der Shader A als 1.0 (V# DST_SEL_W = 1).
Shaderblock 0xE00 Byte. Bestehen die Tests, läuft Composite auf der 3D-Einheit;
sonst weiter graphics.library. Offen: Blit 512² 184 µs (alt 93), Blit 16² (Ausreißer).

**0.40 -- Speichertakt (MCLK) 150 -> 450 MHz.** Messung 0.39: SCLK 849,999 MHz wie der
alte Treiber (Takt-Schritt erfolgreich, Ring-Test ok), 2D-Rate aber noch 2,5-4x
unter dem alten Treiber (Fill 512x512 265 us gegen 94 us; Blit 427 gegen 101 us;
vor 0.39 441/663 us). Verbleibender Unterschied bei den Takten: Speicher-PLL
(alt CLKF 133,04 / post_div 1 / VCO_MODE 0, bei uns Boot-Wert 88,11 / 2 / 1).
Erklärung für 0.38: das PowerPlay-Level nennt 1400 MHz, die VBIOS-FirmwareInfo
aber ulASICMaxMemoryClock = 600 MHz -- SetMemoryClock ignorierte die Anforderung
(MPLL unverändert). Rechnung: YCLK = Ref x CLKF / (post_div x 8) ergibt für den
Boot-Zustand 148,7 MHz (VBIOS: 150) und für den alten Treiber 449 MHz = 3x Boot.
Jetzt: Ziel = 3 x VBIOS-Standard (450 MHz), begrenzt auf ASIC-Maximum, davor
VDDCI des PowerPlay-Levels; danach MPLL prüfen (CLKF 100..170 und GRBM lesbar),
sonst zurück auf den Standardtakt. Log: `clock: SetMemoryClock 450 MHz: MPLL_FUNC_CNTL_1 ... -> ...`.
Hinweis: die Gleichung ist aus zwei Registerständen und dem VBIOS-Bootwert
abgeleitet, nicht aus einer Referenz; die MPLL-Werte im nächsten Log/--hw
müssen CLKF ~133, post_div 1 zeigen, sonst stimmt die Annahme nicht.

**0.39 -- Takt: VBIOS-Standardtakt (850 MHz) statt höchstem PowerPlay-Level.**
Boot-Log 0.38 (erste echte Messung des Takt-Schritts): PowerPlay-Tabelle gelesen
(4 Zustände; Level 1020/1070 MHz haben virtuelle Spannungs-IDs 0xFF01/0xFF02,
Spannung wurde übersprungen), SPLL 149 -> 1069 MHz in 4 Stufen erfolgreich
(der ATOM-Weg funktioniert!), SetMemoryClock ohne Änderung des MPLL -- aber
danach `gfx: ring test failed` (CP startet nicht: 1070 MHz bei Boot-Spannung).
Die DMA-Engine lief mit dem höheren Takt 16000 MB/s statt 4571 MB/s (Fill 32 MB).
Fehler von mir: höchsten Level ohne gesetzte Kernspannung angewendet. Jetzt:
Ziel = FirmwareInfo-Standardtakt (der alte Treiber läuft damit auf 849,999 MHz);
liegt der Wert außerhalb 300..900 MHz, 850 MHz. Die hohen PowerPlay-Level werden
nur noch geloggt (brauchen EVV/Leckstrom-Spannung wie Linux si_dpm). Speichertakt:
FirmwareInfo-Standard, davor VDDCI des PowerPlay-Levels. Log zeigt jetzt die
FirmwareInfo-Werte (Standard/Treiberziel/ASIC-Max, Motor und Speicher).

**0.38 -- Takt-Ablauf wie RadeonHD.chip (Spannung, Motor-, Speichertakt aus PowerPlay).**
0.37-Probe: SCLK weiter 150 MHz. Der Ghidra-Dump des alten Treibers zeigt seinen
Ablauf: PowerPlay-Zustände aus dem VBIOS lesen, dann SetVoltage (VDDC, Typ 1),
SetVoltage (VDDCI, Typ 4), SetEngineClock (Tabelle 0x0A), SetMemoryClock (0x0B)
-- Spannung zuerst. 0.36/0.37 setzten nur den Takt, ohne Spannung.
`radeon_atom_raise_clocks()` (vorher `_sclk`) liest jetzt die PowerPlayInfo
(`pptable.h`, SI-Clock-Info wie Linux `si_parse_power_table`), loggt jede
Stufe (`clock: PowerPlay state N level M: e/m/vddc/vddci`), nimmt den Level mit
dem höchsten Motortakt und wendet an: VDDC, VDDCI (mV, SetVoltage v1.2/1.3;
Werte 0 und >= 0xFF01 sind Flags und werden übersprungen), Motortakt in Stufen
mit SPLL-Rücklesen und Rückfall, zuletzt Speichertakt (MPLL vorher/nachher im
Log). Ohne lesbare PowerPlay-Tabelle: nur FirmwareInfo-Standardtakt wie 0.37.
Alles im Log mit `clock:`. Nicht geprüft auf echter Hardware.

**0.37 -- Takt-Setup meldet jeden Grund im Log.** Der Probe-Lauf nach 0.36 zeigte
SCLK weiter 150 MHz (SPLL unverändert); ob 0.36 überhaupt lief oder der Schritt
still übersprungen wurde, war aus den Probe-Daten nicht erkennbar. Jetzt schreibt
`radeon_atom_raise_clocks()` immer eine `clock:`-Zeile (ATOM da / Shared /
Chip, aktueller Takt, VBIOS-Standardtakt, fehlende Tabelle, fehlgeschlagene
Tabelle, Ergebnis) -- auch der Stub ohne ATOM.

**0.36 -- Motortakt (SCLK) wird gesetzt: 150 -> 850 MHz.** Messung mit
`radeon_probe --all` (0.35-Tool, Pitcairn): RadeonHD.chip läuft mit SCLK
849,999 MHz (SPLL FB_DIV 62,96, post_div 2), radeon.chip mit 149,999 MHz
(FB_DIV 44,44, post_div 8) -- die Karte bleibt im untersten Boot-Zustand.
Faktor 5,7 passt zu den 4-6x langsameren Fills/Blits; dazu passt, dass DMA-Fill
und 3D-Fill im Treiber-Diag exakt gleich schnell sind (beide hängen am SCLK).
Neu: `radeon_atom_raise_clocks()` (radeon_atom_glue.c), aufgerufen in
`rchip_init.c` nach dem ATOM-Setup, vor dem Grafikstart. Wie Linux `radeon_pm`
ohne DPM: `ulDefaultEngineClock` aus der VBIOS-FirmwareInfo -> Command-Table
SetEngineClock (10-kHz-Einheiten). Schutz: nur Tahiti..Hainan, nicht im
Shared-Modus, Ziel muss 300..1500 MHz sein, Anfahren in Stufen (300/500/700/Ziel),
nach jeder Stufe SPLL zurücklesen (+-3 %, bis 20 ms warten) und GRBM_STATUS
prüfen; bei Abweichung zurück auf den Startwert. Die Versorgungsspannung wird
nicht angefasst (der alte Treiber läuft bei 850 MHz ebenfalls ohne
DPM/SMC-Code, soweit bekannt). Log: `clock: engine clock 150 -> 850 MHz`.
NICHT erledigt: Speichertakt (MCLK). Die MPLL-Felder unterscheiden sich
ebenfalls (alt: CLKF 133/post_div 1, neu: CLKF 88/post_div 2, VCO_MODE 1);
umstellen braucht den MC-Sequenzer (Linux: SMC/DPM) und würde das Display
stören -- erst nach Messung, ob der SCLK allein reicht. Weitere Befunde aus den
Probe-Läufen: Golden-Register des Grafikblocks stimmen jetzt zwischen altem
Treiber, Linux und uns überein (außer PA_SC_MODE_CNTL_1: alt 0, Linux 0x4E000000
unter Maske); Tiling-Tabelle identisch in beiden Treibern (11 von 32 wie Linux).
Composite-Selbsttest (Src_Over, Pixel 1-3) schlägt weiter fehl -- Ursache offen.

**0.35 (Nachtrag 2) -- `radeon_probe --hw` und `--all`:** Das Probe-Tool ist
jetzt vollständig, damit nicht bei jedem Test neu angefangen werden muss.
`--hw` (neu, `src/radeon/radeon_report.c`) meldet read-only: SCLK aus den SPLL-
Registern (Formel aus Linux `si_dpm.c`, Referenztakt aus der ATOM-FirmwareInfo
des BIOS, sonst als „ASSUMED" gekennzeichnet), XCLK, die MPLL-Felder des
Speichertakts (roh; MCLK selbst braucht SMC/ATOM und wird nicht geraten),
aktuellen Power-State-Index, GPU-Temperatur, Lüfter, Aktivität
(GRBM/SRBM/CP_STAT), Clock-Gating-Register, Speichertyp/Kanäle/Busbreite/
Zeilengröße, die Tiling-Tabelle GB_TILE_MODE0..31 gegen die Linux-Tabelle des
Chips (je 1/2/4 KB Zeilengröße, bester Treffer, abweichende Einträge einzeln)
und den PCIe-Link (Konfigurationsraum). `--all` = `--regs --hw --bench
--watch 5` und danach `--gfx` in einem Lauf. Sicherheit (das Tool läuft gegen
eine Karte, die ein anderer Treiber benutzt): nur direkte Registerlesezugriffe
im BAR, keine indirekten Register (SMC_IND, PCIE_INDEX, GRBM_GFX_INDEX), keine
ATOM-Ausführung, keine Warteschleifen, begrenzter Capability-Walk, Register mit
Lesewert 0xFFFFFFFF werden als nicht lesbar gemeldet. Hosttest:
`radeon_si_sclk_khz()` (Rechenprobe 1000 MHz), Golden-Regeln (Shared = nie
schreiben, Maskenregel, nur Grafikblock), Report auf Fake-Registern.

**0.35 (Nachtrag) -- `radeon_probe --regs` und gemeinsame Tabelle:** Die Linux-
Golden-Tabellen stehen jetzt komplett (170 Einträge: Tahiti, Pitcairn, Verde,
Oland, Hainan, mit Registernamen) in `src/radeon/radeon_golden.c`, gemeinsam
für Treiber und Tool. Treiber: `radeon_golden_apply_gfx()` schreibt die
Einträge des Grafikblocks (Spalte `apply`). Tool: `radeon_probe --regs` liest
alle Einträge read-only (auch im Shared-Modus unter einem anderen Treiber) und
druckt je Register Ist-Wert, Linux-Wert und `same`/`DIFFERENT`, dazu eine
Zusammenfassung. So lässt sich unter dem alten RadeonHD.chip, unter dem
Skeleton ohne und mit 0.35 vergleichen, welche Werte wirklich fehlen.
Nicht enthalten, weil von GRBM_GFX_INDEX abhängig: Clock-/Power-Gating-
Tabellen. Es gibt in Linux keine Liste „aller Register mit Sollwert"; Sollwerte
stehen nur in den Golden-Tabellen, in den Init-Konstanten (`si_gpu_init`, schon
portiert) und im Clear-State (`si_default_state`, schon im Treiber).

**0.34:** Log von 0.33: Die Quelle wird korrekt gelesen (Rücklesen = Soll),
und die Tests „Src mit Skalierung" und „bilinear" bestehen. Nur Src_Over über
mehrere Pixel schlägt fehl: Pixel 0 stimmt, Pixel 1–3 nicht, obwohl Pixel 1
deckend ist und das Ziel gar nicht einfließen dürfte. Der Fehler liegt also
beim Überblenden (der Farbblock liest das Ziel), nicht bei der Quelle. Der
Cache-Abgleich (SURFACE_SYNC) in `begin_op` läuft vor dem Programmieren des
Farbpuffers; jetzt folgt ein zweiter Abgleich (CB + Textur-Caches) direkt
vor dem Zeichnen. Das ist eine Vermutung, nicht bewiesen; besteht der Test
weiter nicht, bleibt Composite bei graphics.library (kein Bildfehler).
Zusätzlich gemessen am alten Treiber: er weicht bei Src_Atop/Xor/Dest_Atop
um bis zu 5 pro Byte von der Software ab, Maximum/Minimum stark; die
Toleranz ist also kein Maßstab für „falsch".

**0.33:** Log von 0.32: der Farbfehler ist behoben (Pixel 0 des Selbsttests
stimmt), Pixel 1 (Quelle `FF 10 20 30`, deckend) kam als `FF 50 FF A9` zurück.
Das lässt sich aus Quell- und Zielfarbe nicht ableiten: der Shader hat ein
Texel gelesen, das nicht dem entspricht, was die CPU geschrieben hat. Naheliegend:
die per PCI-Fenster geschriebenen Quellwörter waren noch nicht im Kartenspeicher
(gepostete Schreibzugriffe, der HDP-Flush läuft über ein anderes BAR). Jetzt
werden die Wörter vor dem Flush zurückgelesen (`comp_flush`). Der Selbsttest
läuft außerdem mit allen drei Fällen unabhängig, loggt je Fehlpixel Wert,
Sollwert, Quelle und Rücklesewert und schaltet nur ab, was durchfällt (Src_Over
und Src mit Skalierung für den Hook, bilinear getrennt).

**0.32:** Korrektur zu 0.31. Der Selbsttest von 0.31 schlug auf der Karte fehl
(`composite Src_Over test failed at pixel 0: 0xFF00FF00, want 0xFF902050`),
der Slot blieb leer, `--gfx` zeigte weiter 14 von 15 Rückfällen. Ursache:
`SPI_SHADER_COL_FORMAT` stand auf 4; das ist `FP16_ABGR` (gepackte Halbfloats),
der Shader exportiert aber vier 32-Bit-Floats: `SPI_SHADER_32_ABGR` = 9.
Aus dem Log von RadeonHD.chip (Stufe 4 von `--gfx`): Auch der alte Treiber
weicht von graphics.librarys Software ab (Src_Over bis 3, Atop/Xor bis 5 je
Byte; Maximum/Minimum stark), die vormultiplizierte Rechnung ist also die
gleiche wie dort.

**0.31:** Composite auf der GPU. Messung `radeon_probe --gfx` unter beiden
Treibern: RadeonHD.chip erledigt alle 15 Porter-Duff-Operatoren (512x512
Src_Over 389 us), radeon.chip ließ 14 von 15 graphics.library in Software
über den Kartenspeicher laufen (402 ms, die CPU liest VRAM mit ~5 MB/s). Das
ist der Grund für das zähe Zeichnen mit Workbench-Effekten (Schatten,
Transparenz). Der alte Treiber trägt seinen Composite-Einsprung in
BoardInfo-Slot 50 (Offset 0x1da, `_fp50`) ein; Ghidra hatte die Funktion
(13 KB, schreibt PM4-Pakete) nicht als Funktion angelegt, sie wurde ab
0x01022658 nachträglich zerlegt.
- Aufruf (aus dem Prolog des alten Treibers, r3..r10 und neunter Parameter
  auf dem Stack): `ULONG hook(bi, operator, srcBitMap, dstBitMap,
  srcExtra, dstExtra, srcMaskExtra, dstMaskExtra, tags)`. Quell- und
  Zielbitmap als `BitMapExtra` (+0x1c Memory, +0x20 BytesPerRow, +0x24
  RGBFormat, +0x28/+0x2a Breite/Höhe). Rückgabe 0 oder 3
  (`COMPERR_SoftwareFallback`), 6 bei unbekanntem Operator.
- `rchip_Composite` (`rchip_accel.c`): Tags lesen (Src/Dest-Rechteck, Offset,
  Scale, SrcAlpha, Flags), wie der alte Treiber das Ziel-Rechteck mit dem
  skalierten Quell-Rechteck schneiden, dann `radeon_si_gfx_composite()`.
  Unterstützt: 15 Operatoren, 32 Bit mit Alpha (A8R8G8B8, A8B8G8R8,
  R8G8B8A8, B8G8R8A8) auf beiden Seiten, Skalierung, `COMPFLAG_SrcFilter`
  (bilinear), SrcAlpha (Modulation und Override), `IgnoreDestAlpha`.
  Rückfall an graphics.library (3, im Log `composite: software fallback
  (...)`): Alpha-Masken, DestAlpha, Vertex-Arrays, Color1Modulate, andere
  Formate (16 Bit, 24 Bit, YUV), Quelle gleich Ziel, Bitmap nicht im
  Kartenspeicher. Sichtbare Bildschirme (BMEF_VISIBLE/DISPLAYABLE) zählen
  als Ziel ohne Alpha (Zielalpha = 1).
- `radeon_si_gfx_composite()` (`radeon_si_gfx.c`): Pixel-Shader holt den
  Quellpixel mit einem getypten Buffer-Load (8_8_8_8 UNORM, die
  DST_SEL-Felder des V# ordnen die Bytes des Quellformats nach R,G,B,A),
  multipliziert die Farbe mit dem Alpha und exportiert vier Floats; die
  Mischung mit dem Ziel macht der Color-Block (`CB_BLEND0_CONTROL`, Faktoren
  je Operator, MIN/MAX für Minimum/Maximum, `COMP_SWAP` je Zielformat). Zwei
  Shader (nächster Nachbar, bilinear mit vier Loads und Lerp der
  vormultiplizierten Werte), mit llvm-mc (`-mcpu=tahiti`) assembliert und
  gegen die bekannten Kodierungen der vorhandenen Shader geprüft.
  Der Operator `Src` schreibt die Farbe unverändert (nicht vormultipliziert).
- Selbsttest beim Start (`comp_selftest`): Src_Over über vier Pixel,
  `Src` mit Skalierung 2, bilinear halb zwischen zwei Texeln, gegen die
  CPU-Rechnung. Fällt er durch, steht im Log `gfx: composite self-test
  failed (...)` und der Slot bleibt leer (graphics.library macht es selbst);
  die übrige 2D-Zeichnung bleibt davon unberührt.
- Bekannte Grenze: Das Ziel wird als vormultipliziert gemischt. Für ein
  deckendes Ziel (Bildschirm, übliche Offscreen-Bitmaps) ist das genau; bei
  Operatoren, die ein halbtransparentes Ergebnis erzeugen (In, Out, Xor,
  Dest_*), steht im Ziel die vormultiplizierte Farbe.
- Statistik: `stats: composite: N on the 3D engine ..., M left to
  graphics.library`; die Zeile `time in the drawing slots` hat jetzt auch
  `Composite`. Die ersten vier Aufrufe loggen ihre Rohargumente
  (`composite: call op ...`), damit die Argumentreihenfolge belegt ist.
- `radeon_probe --gfx` hat eine vierte Stufe: je Operator das Ergebnis des
  Treibers gegen `COMPFLAG_ForceSoftware` (graphics.library) auf 64x64
  Pixeln, größte Abweichung je Byte A R G B und Zahl der abweichenden
  Pixel. So sieht man, ob die Rechnung (vormultipliziert/nicht) mit der von
  graphics.library übereinstimmt.
- Offen: die Taktfrage (SCLK/MCLK, Power-States) ist noch nicht gemessen; die
  4–6 fach langsameren einfachen Fill/Blit-Raten bei 128²/512² bleiben zu
  klären (alter Treiber: 4-KB-CP-Ring, kein DMA, andere MC-Lage).

**0.30:** Die 3D-Zeichenschiene (`radeon_si_gfx.c`) arbeitet nicht mehr
mit „Registerzugriffe, Barriere und Fence bei jeder Operation". Jeder
Schritt für sich, in der Statistik einzeln sichtbar (`step 1` bis `step 5`
und `step time`):

1. **RPTR-Cache:** der Lesezeiger des CP-Rings wird nur noch aus dem
   Register gelesen, wenn der zuletzt gesehene Wert „fast voll" ergibt.
2. **Zustands-Cache:** Farbpuffer/ROP (CB) und Pixel-Shader werden nur neu
   in den Ring geschrieben, wenn sie sich ändern (die Zeilenzahl des
   Farbpuffers wird auf 64 aufgerundet, damit andere Zeilen derselben
   Bitmap treffen). Pro Operation bleiben Rechteck, Füllwert und Draw.
3. **Barriere nur bei Bedarf:** PS_PARTIAL_FLUSH + SURFACE_SYNC nur, wenn
   die Operation Kartenspeicher im Shader liest (Copy, Template) und vorher
   gezeichnet wurde, wenn die Operation davor gelesen hat, oder wenn CPU
   oder DMA-Engine Speicher geändert haben (`radeon_si_gfx_touch`, in
   `WaitBlitter`/Sync, im DMA-Commit und beim Staging der Template-Bits).
   Zwei Fills hintereinander brauchen keine.
4. **Fence und Doorbell nur bei Bedarf:** Operationen werden in den Ring
   geschrieben; Fence (mit Cache-Flush) und Doorbell kommen nur alle 24
   Operationen, bei Sync, bei vollem Ring oder durch den Nachlauf.
5. **Nachlauf:** ein Task (`radeon.chip flush`, wird mit der ersten
   Operation angelegt, weil timer.device dann offen ist) startet 3 ms nach
   der ersten unbestätigten Operation, was noch im Ring liegt. Läuft der
   Task nicht (kein timer.device, kein Task), startet jede Operation wie
   vorher sofort.
6. **Sync ohne Arbeit** (`WaitBlitter` bei leerer Engine) greift nicht mehr
   auf Register oder Karten-Speicher zu.

**Nicht umgesetzt: GART.** Ring, Fence und Lese-Zeiger-Rückschreibung in
Systemspeicher zu legen wäre eigene Arbeit (Seitentabelle und VM-Kontext
programmieren, DMA-Adressen der Systemseiten, Cache-Verwaltung auf dem
nicht kohärenten PPC). Der Grund dafür – CPU-Lesen aus dem VRAM mit ca.
5 MB/s – fällt mit 1 bis 4 weitgehend weg, weil die CPU Ring-Zeiger und
Fence kaum noch liest. Ob GART danach noch etwas bringt, zeigen
`step time` und die Zeit in den Slots.

Ungetestet auf Hardware: gebaut und mit `hostcheck` geprüft, der Task und
die Barriere-Regeln laufen erst auf dem AmigaOne.

**0.29:** Nur Messung. Die `--watch`-Läufe (30 s Workbench mit Effekten):
RadeonHD.chip: 262 Einreichungen im CP-Ring (93 664 Dwords), Probe-Tool
bekam rund 19 Mio. Abtastungen. radeon.chip: 120 Einreichungen
(303 144 Dwords), das Probe-Tool kam in vielen Sekunden nur auf 1 bis
6000 Abtastungen, insgesamt etwa 1,1 Mio. Die GPU war bei beiden zu 0 %
ausgelastet. Die CPU (oder der Bus) ist also bei radeon.chip fast ständig
belegt. Die Statistik zeigt jetzt, wie viel Zeit der Treiber selbst in
seinen Zeichen-Slots verbringt (je Slot in ms, im Verhältnis zur Zeit seit
der letzten Zeile). Ist die Summe klein, liegt die Last außerhalb des
Treibers (graphics.library, Anwendungen am VRAM).

**radeon_probe `--watch [Sekunden]`:** tastet einmal pro Sekunde den
Busy-Zustand der GPU (GRBM_STATUS) und die Zeiger von CP-Ring und beiden
DMA-Ringen ab (nur lesend, geht auch neben einem laufenden Treiber) und
zeigt, wie viele Dwords die Engine verbraucht hat und wie oft ein Treiber
etwas eingereicht hat. Gleiche Handgriffe in der Workbench einmal unter
RadeonHD.chip und einmal unter radeon.chip, dann vergleichen.
Hinweis zu den Probe-Logs: die Zeile „CP: ME halted" im radeon.log steht
vor dem Start der Engine (die Karte kommt frisch aus dem POST), die Zeile
„ME running" in der Probe wurde bei laufendem Treiber geschrieben – das ist
derselbe Zustand zu verschiedenen Zeitpunkten, kein Unterschied zwischen
den Treibern. Wirklich verschieden: RadeonHD.chip legt den Speicher auf
GPU-Adresse 0xC0000000 (System-Aperture gesetzt), nutzt einen 4-KB-CP-Ring
und keinen DMA-Ring; radeon.chip lässt 0xF400000000, 64-KB-CP-Ring und DMA0.

**0.28:** Nur Messung. Log mit 0.27: mit Workbench-Effekten (Schatten
usw.) zäh, ohne Effekte wie der alte Treiber. Alles läuft auf der GPU
(0 Fallbacks), aber 3D-Fills gehen in Zehntausenden in wenigen Sekunden
durch (92 000 auf 220 000), je ca. 16 µs Aufwand. Die Statistik zeigt jetzt
die Größenverteilung der 3D-Fills und -Copies und wie viele nur 1 Pixel hoch
oder breit sind.

**0.27:** BoardInfo-Flags wie bei RadeonHD.chip. 0.26 (mit `BIF_BLITTER`)
war beim Fensteröffnen und GUI-Zeichnen langsamer als 0.24, obwohl alle
18 470 Aufrufe der Statistik auf der GPU liefen (kein Rückgabewert an
graphics.library, nichts von der CPU in radeon.chip gezeichnet). Die
Langsamkeit kommt also von dem, was graphics.library selbst im VRAM macht.
Der alte Treiber setzt in der HardwareInit nur `NOMEMORYMODEMIX`,
`HARDWARESPRITE`, `BLITTER` (und `VBLANKINTERRUPT`) und lässt die obere
Hälfte der Flags unberührt; `SoftSpriteFlags` setzt er auf 0, `BitsPerCannon`
auf 8. radeon.chip setzte zusätzlich `GRANTDIRECTACCESS`, `NOMASKBLITS`,
`NOC2PBLITS` und `INDISPLAYCHAIN` (Flags 0x04D08001). Jetzt identisch zum
alten Treiber (ohne VBLANKINTERRUPT, den es hier nicht gibt).

**0.26:** Die `stats:`-Zeilen werden jetzt auch bei jedem SetDisplay und
SetDPMSLevel geschrieben (nur wenn sich etwas geändert hat), nicht nur alle
5 s aus WaitBlitter. Grund: Ein Dump nach längerer Nutzung mit
Bildschirmschoner (0.24, 30 min) enthielt nur den Zustand vom Boot.

**0.25:** `BIF_BLITTER` wieder gesetzt. Grund: RadeonHD.chip setzt es.
Im Binary setzt die Blitter-Einrichtung (`FUN_010039b0`) nach erfolgreichem
Setup Bit 15 der Board-Flags (`BIF_BLITTER`), und sie belegt genau fünf
Slots: WaitBlitter, FillRect, InvertRect, BlitRect,
BlitRectNoMaskComplete (nicht BlitTemplate, BlitPattern, DrawLine,
Planar). radeon.chip belegt dieselben (plus BlitTemplate/BlitPattern auf der
3D-Einheit), hatte BIF_BLITTER aber seit 0.13 aus. Damit liegen alle
Bitmaps im VRAM und die Engines blitten zwischen ihnen; ohne das schreibt
die CPU jeden Fensterinhalt mit ~65 MB/s in den ungecachten VRAM. Die
`stats:`-Zeilen zeigen, was an graphics.library zurückgeht. Vergleich ohne
Codeänderung: Tooltype `NOBLITTER` von PCIGraphics.card.

**0.24:** Die Write-Through-Zuordnung des Kartenspeichers (0.22/0.23) ist
wieder draußen, der VRAM ist wie vorher cache-inhibited. Gemessen
(QEMU-AmigaOne, Pitcairn): Auch RadeonHD.chip lässt den kompletten VRAM
auf `CI` (`radeon_probe`: `0x90000000..0x9fffffff CI (0x82)`), und selbst
nach `HardwareInit` von radeon.chip steht der VRAM wieder auf CI, obwohl
der Treiber ihn dort auf 0x81 gesetzt hatte (etwas danach überschreibt es).
Die Lesetests beider "Cache"-Läufe liefen mit 5 MB/s, also ungecacht. QEMU
bildet keinen CPU-Cache nach; die Cache-Frage lässt sich dort nicht klären.
Der Unterschied zum alten Treiber liegt also woanders.

**0.23:** Messungen, damit man nicht raten muss. Beim Start (Ende von
`rchip_accel_init`, rund 1-2 s) schreibt radeon.chip Zeilen `diag: ...` ins
Debug-Log (`DumpDebugBuffer`): (1) CPU-Lese-/Schreibgeschwindigkeit auf
Kartenspeicher, reserviertem Block und Hauptspeicher; (2) Datenprüfung nach
GPU-Schreibzugriffen (DMA-Füllen/-Kopieren, 3D-Füllen/-Kopieren, auch
CPU -> GPU -> CPU), PASS/FAIL; (3) Durchsatz von DMA und 3D in MB/s sowie
Kosten einer kleinen Operation (eingereiht und mit Warten). Dazu alle 5 s
`stats: ...` im Betrieb: wie viele Aufrufe pro Slot an graphics.library
zurückgehen (mit mittlerer Größe), wie viel nicht gezeichnet wurde und wie
viel die CPU in radeon.chip zeichnete. Genutzt wird der obere 4-MB-Bereich
des Kartenspeichers und der Scratch-Bereich; beide werden überschrieben.
`radeon_probe` zeigt zusätzlich eine MMU-Karte und mit `--bench` die
CPU-Lesegeschwindigkeit. Der Messblock (`rchip_diag`) kann nach der
Auswertung wieder raus.

**0.21:** Die 3D-Einheit arbeitet asynchron: Jede Operation beginnt mit
einer Barriere (PS_PARTIAL_FLUSH + SURFACE_SYNC: Farb-Caches
zurückgeschrieben, Textur-/Shader-Caches ungültig – so darf eine
Operation lesen, was die vorige schrieb) und endet mit einem Fence; der
Treiber wartet aber nicht mehr darauf. Gewartet wird nur, wenn die CPU an
den Kartenspeicher geht: WaitBlitter (graphics.library ruft es von 92
Stellen aus vor CPU-Zugriffen auf), die CPU-Rückfälle in radeon.chip,
FreeCardMem, vor jeder DMA-Operation und wenn der Staging-Bereich
umläuft. GFX-Ring 64 KB (+128 KB), Staging jetzt als Ring (+256 KB,
768 KB). Auch kleine Füll-/Kopieroperationen gehen jetzt an die Karte.
Die Füllraten-Messung beim Start läuft asynchron (64 × 512²).

**0.20:** 8- und 16-Bit-Bildschirme waren über die 3D-Einheit falsch
(z. B. der ScreenMode-Testbildschirm in 8 Bit): Füllwert und Stiftfarben
gingen als 32-Bit-Muster an den Farbpuffer, und der einkanalige
UINT-Farbpuffer begrenzt auf sein Maximum – 8 Bit wurde 0xFF, 16 Bit
0xFFFF. Jetzt bekommt er die Bytes des Pixels als Zahl in Pixelgröße
(Little Endian). Der Selbsttest prüft jetzt auch 8 und 16 Bit.

**0.19:** Über die 3D-Einheit zusätzlich: InvertRect (ROP3 0x55),
BlitTemplate (Text) und BlitPattern (Muster) mit allen Zeichenmodi (JAM1,
JAM2, COMPLEMENT, INVERSVID) über einen Pixel-Shader, der ein Bit pro
Pixel aus einem Byte-Array liest (MSB zuerst; Muster mit Umbruch 16 ×
2^Size, Anfang bei XOffset/YOffset wie WinUAEs uaegfx). Die Bits liegen im
RAM; die CPU kopiert sie in einen Staging-Bereich im VRAM (+128 KB, 896 KB).
Überlappende Kopien (Scrollen) über die 3D-Einheit in Bändern durch den
Scratch-Bereich (zwei Draws je Band). Selbsttest um Template JAM1/JAM2
erweitert. Neu im Log: `SPI_STATIC_THREAD_MGMT` (Recheneinheiten, auf
denen Pixel-/Vertex-Shader laufen dürfen; ist nicht alles frei, wird es
freigegeben wie bei Mesa auf GFX6) und eine Füllraten-Messung (8 × 512²).
DrawLine bleibt bei graphics.library, bis die Bedeutung der Felder der
Line-Struktur gesichert ist.

**0.18:** Nach einem Warmstart (oder QEMU-Neustart mit durchgereichter
Karte) aus RadeonHD.chip heraus lief, was der alte Treiber gestartet hatte,
weiter: Interrupt-Ring, RLC, Interruptquellen, Engines, die Lesezeiger und
Fences über die GART in den Hauptspeicher schreiben. Die Workbench war
dann langsam, nach einem Kaltstart nicht. Jetzt wird vor allem anderen
abgeschaltet wie in Linux `si_irq_disable()` / `si_rlc_stop()`: IH-Ring,
alle Interruptquellen (CP, DMA, GRBM, SRBM, CRTCs, HPD, DAC), RLC, CP,
zweiter DMA-Ring. Das Log nennt, was noch lief.

**0.17:** Zeichnen über die 3D-Einheit (SI): ein RECTLIST pro Rechteck
wie Mesa radeonsi auf GFX6. Vertex-Shader baut die drei Ecken aus dem
Vertex-Index und vier User-SGPRs (Bildschirmkoordinaten, Viewport-
Transformation aus), Pixel-Shader schreibt einen 32-Bit-Wert (Füllen: aus
einem User-SGPR; Kopieren: per Buffer-Load aus der Quelle). Farbpuffer
linear-aligned (Tile-Mode-Index 8), einkanalig COLOR_8/16/32 UINT – Pixel
gehen als rohe Bits in Speicher-Byte-Reihenfolge durch; die
Rasteroperation macht der ROP3 des Farbblocks (alle 16 Minterms von
BltBitMap, nicht mehr nur Kopieren/Löschen/Setzen). Jede Operation endet
mit EVENT_WRITE_EOP (Caches geschrieben, Sequenznummer ins VRAM) und
wartet darauf. Shader sind GCN1-Maschinencode, mit LLVM `llvm-mc
-mcpu=pitcairn` assembliert (Quelltext im Kommentar). Selbsttest beim
Start (Füllen, Kopieren, XOR) im reservierten Bereich; scheitert er oder
hängt eine Operation, zeichnet die DMA-Einheit wie in 0.16. Überlappende
Kopien in einer Bitmap bleiben bei der DMA-Einheit.

**0.16:** Wie 0.14. Der Test zeigte: 0.14 *ohne* Tooltype `NOBLITTER`
(DMA-Routinen in den Slots, kein `BIF_BLITTER`) bootet sauber und die
Workbench ist flott; *mit* `NOBLITTER` (graphics.library in allen Slots)
wurden Flächen erst weiß und alles war langsam. 0.15 hatte die Slots wie
`NOBLITTER` graphics.library überlassen und war damit ein Rückschritt –
zurückgenommen (`RCHIP_DMA_SLOTS 1`).

**0.15 (zurückgenommen):** DMA-Routinen nicht in die Slots gesetzt, auf
Grund einer falschen Annahme über den `NOBLITTER`-Test.

**0.14:** Die 3D-Einheit (Befehlsprozessor CP, GFX-Ring) wird gestartet,
mit eingebauter Microcode wie bei RadeonHD.chip (dort steckt sie ebenfalls
im Treiber; der Firmware-Ordner enthält nur die UVD-Video-Firmware).
Microcode: `firmware/radeon/<chip>_{pfp,me,ce}.bin` aus linux-firmware,
unverändert per `.incbin` eingebunden (AMD-Lizenz `LICENSE.radeon`).
Ablauf wie Linux `si_startup()`: `si_gpu_init()` (Golden-Adresskonfiguration,
Tiling-Tabelle, Render-Backends, SPI), `si_cp_load_microcode()`,
`si_cp_resume()` für Ring 0, `si_cp_start()` (ME_INITIALIZE,
CE-Partitionen, `si_default_state`, CLEAR_STATE), dann der Ringtest
(`r600_ring_test()`: CP schreibt 0xDEADBEEF in ein Scratch-Register). Ohne
Write-back, ohne RLC, ohne Compute-Ringe 1/2, ohne GUI-Idle-Interrupt.
Gezeichnet wird damit noch nichts; scheitert der Test, wird der CP wieder
angehalten und alles bleibt wie in 0.13.

**0.13:** `BIF_BLITTER` wieder aus (wie bis 0.6). Mit ihm liegen alle
Bitmaps im VRAM, und was die DMA-Einheit nicht kann (Symbole mit
Transparenz, Text, Muster), rechnet graphics.library mit der CPU direkt im
ungecachten VRAM – lesend wie schreibend. Der Test mit dem Tooltype
`NOBLITTER` bestätigte: ohne ist die Workbench flotter. Die DMA-Einheit
füllt und kopiert weiter im Kartenspeicher (Bildschirme).
`BIF_BLITTER` kommt zurück, wenn die 3D-Einheit Text und Compositing
übernimmt.

**0.12:** In 0.10/0.11 fehlte in ScreenMode die Hälfte der Modi
(1680×1050, 1920×1080). Mit automatischer Monitorerkennung baut
graphics.library die Modi aus der EDID selbst und prüft sie gegen die
Pixeltakte des Treibers (PixelClockCount, GetPixelClock,
ResolvePixelClock). Bisher waren das die Takte der eigenen Modi, ungeordnet,
in 0.8 zufällig mit Lücken (Zähler 15, Rest 0). Jetzt eine aufsteigende
Tabelle wie Picasso96 sie erwartet: 20 MHz bis zur Grenze von Ausgang und
Monitor in höchstens 255 gleichen Schritten; eigene Modi behalten ihren
genauen Takt.

**0.11:** 0.9 und 0.10 blieben nach dem Bootbildschirm schwarz. Ursache:
radeon.chip merkte sich beim Start die Einträge von graphics.library in
FillRect/BlitRect/BlitRectNoMaskComplete als Rückfall – das waren aber
nur deren Marken (Datenadressen, kein Code); der erste nicht
beschleunigbare Aufruf sprang in Daten. Jetzt geht der Rückfall zur
Laufzeit an den `*FB`-Slot (siehe Abschnitt 4).

**0.10:** Nur noch Radeon-Code. Eigene Kartenspeicher-Verwaltung
(`rchip_mem.c`: Blöcke 256-Byte-ausgerichtet für die Bildquelle,
FreeCardMem wartet auf die DMA-Einheit, Tabelle bis 2048 Blöcke), eigene
Modusverwaltung (`rchip_modes.c`: eine Liste für Picasso96 und
Moduswechsel, ohne Doppeleinträge), eigenes CPU-Zeichnen als letzter
Rückfall (`rchip_cpu.c`, alle 16 Rasteroperationen, Ebenenmaske in
8 Bit). Alle Dateien aus der früheren Vorlage sind entfernt.

Versionsnummern: bis zur ersten fertigen Fassung 0.x (lib_Version 0,
lib_Revision x); die Stände 1.1 bis 1.8 aus den ersten Tests entsprechen
0.1 bis 0.8.

## 6. Bauen

`radeon_probe_os4_build.sh` (Docker-Image mit `ppc-amigaos-gcc`) baut
`build/radeon/radeon.chip` und `radeon_probe` und kopiert sie nach `dist/`.
Direkt: `make -f Makefile.radeon chip`.

Der `.chip` wird mit `-mcrt=newlib -nostartfiles` gelinkt, ohne
newlib-Laufzeit: `radeon_klibc.c` liefert `memset`, `memcpy`, `memmove`,
`memcmp`, `strlen`, `strncmp`; Logausgaben gehen direkt auf
`IExec->DebugPrintF`. Offen bleiben beim Teil-Link nur die
libgcc-Funktionen für 64-Bit-Division.

`make -f Makefile.radeon hostcheck ATOM=1` und `hostcheck-test` prüfen den
Hardware-Teil auf dem Host (x86 und mit `qemu-ppc` als Big Endian).

## 7. Testen (QEMU-AmigaOne mit Passthrough)

Einmalig, solange die Workbench mit RadeonHD.chip läuft: in
`SYS:Kickstart/Kicklayout` den bestehenden Abschnitt kopieren und als
zweiten anhängen, darin `LABEL` umbenennen (z. B. `Radeon-Test`) und
`MODULE Kickstart/RadeonHD.chip` durch `MODULE Kickstart/radeon.chip`
ersetzen. Der bisherige Eintrag bleibt Standard.

`radeon.chip` nach `SYS:Kickstart/` kopieren, neu starten, „Radeon-Test“
wählen, in einer Shell `DumpDebugBuffer >RAM:radeon.log`. Beim ersten
Start passt der gespeicherte Bildschirmmodus (der von RadeonHD.chip)
nicht; in den ScreenMode-Einstellungen einen `Radeon:`-Modus wählen und
„Benutzen“ klicken („Speichern“ beträfe auch den Start mit RadeonHD.chip).

## 8. Lizenz

MIT, siehe `LICENSE`. `third_party/atom/` und die aus Linux portierten
Teile behalten ihre Lizenzköpfe (MIT, AMD/Red Hat).
