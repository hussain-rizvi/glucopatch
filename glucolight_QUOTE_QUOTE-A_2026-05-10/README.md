# GlucoLight Patch V1 - Quote Package

**Status:** QUOTE-A (quote stage) — generated 2026-05-10

## What this package IS

A budgetary quotation package for a PCB fabricator. It contains the
mechanical envelope of the GlucoLight Patch V1 board, sufficient for
the manufacturer to quote on:

- PCB area, layer count, stackup
- Surface finish and soldermask
- Approximate complexity (component count, fine-pitch parts)
- Mounting hole count and type

## What this package IS NOT

This is **not a production fabrication package**. The PCB layout for
GlucoLight V1 is in progress. None of the following are included
because they do not yet exist in finalized form:

- Copper layers (top, inner, bottom)
- Soldermask layers
- Silkscreen
- Paste mask
- Pick-and-place / assembly files
- Bill of Materials (BOM)
- Plated through-hole drill (signal vias)

**Do not release these files to production.** Doing so will result in
a non-functional board.

## Files

| File | Purpose |
|---|---|
| `glucolight_QUOTE-A_Edge_Cuts.gbr` | Board outline (Gerber RS-274X) |
| `glucolight_QUOTE-A_User_Drawings.gbr` | Mechanical callouts (optical aperture, battery zone, mount centers) |
| `glucolight_QUOTE-A_NPTH.drl` | Non-plated mounting hole drill (Excellon) |
| `FAB_NOTES.txt` | Stackup, finish, complexity estimate, quote scope |
| `email_to_fab.txt` | Suggested reply to the manufacturer |
| `preview.png` | Visual rendering of the outline |

## Verifying these files

Open the Gerber files in any of:
- gerbv (free, command line: `gerbv *.gbr *.drl`)
- KiCad GerbView (free, GUI)
- https://tracespace.io (browser-based, drag-and-drop)

The outline should render as a 35 x 45 mm rounded rectangle with
4 mounting holes and a circular dashed indicator showing the optical
aperture region.

## Next steps after quote

1. Receive quote from fabricator (PCB + PCBA pricing for 5 units).
2. Complete Stage 0–9 of the GlucoLight pipeline (architecture spec
   through DRC + DFM checks).
3. Submit complete production package: copper, mask, silk, paste,
   PTH drill, P&P, BOM, finalized stackup.
