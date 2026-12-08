# Builds the benchmark comparison workbook from runs of the Version Benchmark.
# usage: python make_workbook.py out.xlsx <run_dir> [<run_dir> ...]   (each run_dir holds results.csv + meta.json)
# Needs openpyxl. The table cells are formulas; open the file in Excel (or recalculate it) to see their values.
import csv, json, os, sys
from openpyxl import Workbook
from openpyxl.chart import BarChart, LineChart, Reference
from openpyxl.chart.label import DataLabelList
from openpyxl.styles import Alignment, Border, Font, PatternFill, Side
from openpyxl.utils import get_column_letter as L

out_path, run_dirs = sys.argv[1], sys.argv[2:]

SHORT = {"Benchmark_common": "Common", "Benchmark_full": "Full", "Terrain_test": "Terrain"}
SCENE_ABOUT = {
    "Benchmark_common": "every primitive type in flat colors, one sun",
    "Benchmark_full": "same layout + materials on the raymarched objects, 3 textured raster meshes, sun + 2 point lights",
    "Terrain_test": "terrain primitive plus a few primitives (v0/v1 have no terrain)",
}

runs = []
for d in run_dirs:
    rows = list(csv.reader(open(os.path.join(d, "results.csv"), newline="")))
    meta = json.load(open(os.path.join(d, "meta.json")))
    runs.append({"dir": os.path.basename(os.path.normpath(d)), "meta": meta, "rows": rows[1:],
                 "scene": meta["scene"], "short": SHORT.get(meta["scene"], meta["scene"][:20])})
order = {"Benchmark_common": 0, "Benchmark_full": 1, "Terrain_test": 2}
runs.sort(key=lambda r: order.get(r["scene"], 9))

versions, info = [], {}
for r in runs:
    for v in r["meta"]["versions"]:
        if v["id"] not in info:
            versions.append(v["id"])
            info[v["id"]] = v

FONT = "Arial"
f_body = Font(name=FONT, size=10)
f_bold = Font(name=FONT, size=10, bold=True)
f_link = Font(name=FONT, size=10, color="008000")
f_head = Font(name=FONT, size=10, bold=True, color="FFFFFF")
f_title = Font(name=FONT, size=14, bold=True)
f_note = Font(name=FONT, size=9, italic=True, color="595959")
fill_head = PatternFill("solid", fgColor="305496")
fill_band = PatternFill("solid", fgColor="EEF2F8")
thin = Side(style="thin", color="BFBFBF")
border = Border(left=thin, right=thin, top=thin, bottom=thin)


def style_header(ws, row, c1, c2, height=30):
    for c in range(c1, c2 + 1):
        cell = ws.cell(row=row, column=c)
        cell.font, cell.fill, cell.border = f_head, fill_head, border
        cell.alignment = Alignment(horizontal="center", vertical="center", wrap_text=True)
    ws.row_dimensions[row].height = height


def style_body(ws, r1, r2, c1, c2, font=None):
    for r in range(r1, r2 + 1):
        for c in range(c1, c2 + 1):
            cell = ws.cell(row=r, column=c)
            cell.font, cell.border = font or f_body, border
            if (r - r1) % 2 == 1:
                cell.fill = fill_band


def no_overlay(ch):
    # openpyxl marks titles and legends as overlays, so Excel draws them on top of the plot and tick labels
    for t in (ch.title, ch.x_axis.title, ch.y_axis.title):
        if t is not None:
            t.overlay = False
    if ch.legend is not None:
        ch.legend.overlay = False


def bar_chart(ws, title, ytitle, data_refs, cats, anchor, labels=False, w=17, h=8.5, numfmt=None):
    ch = BarChart()
    ch.type, ch.grouping = "col", "clustered"
    ch.title, ch.y_axis.title = title, ytitle
    ch.height, ch.width = h, w
    for ref in data_refs:
        ch.add_data(ref, titles_from_data=True)
    ch.set_categories(cats)
    ch.x_axis.delete = False
    ch.y_axis.delete = False
    if numfmt:
        ch.y_axis.number_format = numfmt
    if len(ch.series) == 1:
        ch.legend = None
    else:
        ch.legend.position = "b"
    if labels:
        ch.dataLabels = DataLabelList()
        ch.dataLabels.showVal = True
        for k in ("showSerName", "showCatName", "showLegendKey", "showPercent"):
            setattr(ch.dataLabels, k, False)
        if numfmt:
            ch.dataLabels.numFmt = numfmt
    no_overlay(ch)
    ws.add_chart(ch, anchor)


wb = Workbook()

# ---------------------------------------------------------------- Raw Data (all runs)
raw = wb.active
raw.title = "Raw Data"
raw_cols = ["Key", "Scene", "Version", "Metric", "Samples", "Min", "Max", "Mean", "Median", "StdDev"]
raw.append(raw_cols)
for r in runs:
    for row in r["rows"]:
        version, metric = [s.strip() for s in row[0].split("|", 1)]
        raw.append([f"{r['scene']} | {row[0]}", r["scene"], version, metric, int(row[1])] +
                   [float(x) for x in row[2:7]])
style_header(raw, 1, 1, len(raw_cols), height=18)
style_body(raw, 2, raw.max_row, 1, len(raw_cols))
for rr in range(2, raw.max_row + 1):
    for c in range(6, 11):
        raw.cell(row=rr, column=c).number_format = "0.000"
for col, w in zip("ABCDEFGHIJ", [62, 18, 18, 30, 9, 11, 11, 11, 11, 11]):
    raw.column_dimensions[col].width = w
raw.freeze_panes = "B2"
raw.cell(row=raw.max_row + 2, column=1, value="Source: results.csv of each run in Assets/Data/comparison/ on the benchmarks "
         "branch. Times in ms, VRAM in MiB, pool figures in bricks. Key = scene | series name, used by the lookups on "
         "the other sheets.").font = f_note

# ---------------------------------------------------------------- per-scene detail sheets
DETAIL_FIRST = 6
scene_cells = {}


def lookup(scene, row, suffix):
    return (f"=IFERROR(INDEX('Raw Data'!$H:$H,MATCH(\"{scene} | \"&$A{row}&\" | {suffix}\",'Raw Data'!$A:$A,0)),\"\")")


def lookup_vram(scene, row, suffix):
    # memory deltas are GPU-wide and can read slightly below zero (noise); show them clamped at 0
    inner = f"INDEX('Raw Data'!$H:$H,MATCH(\"{scene} | \"&$A{row}&\" | {suffix}\",'Raw Data'!$A:$A,0))"
    return f"=IFERROR(MAX(0,{inner}),\"\")"


for r in runs:
    meta, scene = r["meta"], r["scene"]
    poses = len(meta["poses"])
    ws = wb.create_sheet(r["short"])
    ws["A1"] = f"{scene}: {SCENE_ABOUT.get(scene, '')}"
    ws["A1"].font = f_title
    ws["A2"] = (f"Run {r['dir']} (engine commit {meta['gitHash']}), {meta['renderSize'][0]}x{meta['renderSize'][1]}, "
                f"{meta['glRenderer'].split('/')[0]}, {meta['warmupFramesPerPose']} warmup + "
                f"{meta['measuredFramesPerPose']} measured frames per view, {meta['bakeRepeats']} bakes per version")
    ws["A2"].font = f_note
    hdr = DETAIL_FIRST - 1
    run_versions = meta["versions"]
    baseline = next((v["id"] for v in run_versions if not v["skipped"]), None)
    heads = ["Version", "Technique", "Source commit"] + [f"Raymarch view {p} (ms)" for p in range(poses)] + \
            ["Raymarch avg (ms)", f"Speedup vs {baseline}", "Bake (ms)", "VRAM after bake (MiB)",
             "VRAM while rendering (MiB)", "Pool slots used", "Dropped bricks"]
    c_p0 = 4
    c_avg = c_p0 + poses
    c_speed, c_bake, c_vb, c_vr, c_pool, c_drop = (c_avg + k for k in range(1, 7))
    for i, h in enumerate(heads, 1):
        ws.cell(row=hdr, column=i, value=h)
    style_header(ws, hdr, 1, len(heads))
    last = DETAIL_FIRST + len(run_versions) - 1
    base_row = next(DETAIL_FIRST + i for i, v in enumerate(run_versions) if v["id"] == baseline)
    for i, v in enumerate(run_versions):
        row = DETAIL_FIRST + i
        ws.cell(row=row, column=1, value=v["id"])
        ws.cell(row=row, column=2, value=v["description"] + (f"  [skipped: {v['skipped']}]" if v["skipped"] else ""))
        ws.cell(row=row, column=3, value=v["sourceCommit"])
        for p in range(poses):
            ws.cell(row=row, column=c_p0 + p, value=lookup(scene, row, f"Raymarch @pose{p} (ms)")).number_format = "0.000"
        a, b = L(c_p0), L(c_p0 + poses - 1)
        ws.cell(row=row, column=c_avg,
                value=f"=IF(COUNT({a}{row}:{b}{row})=0,\"\",AVERAGE({a}{row}:{b}{row}))").number_format = "0.000"
        av = L(c_avg)
        ws.cell(row=row, column=c_speed, value=f"=IFERROR(${av}${base_row}/{av}{row},\"\")").number_format = '0.0"x"'
        ws.cell(row=row, column=c_bake, value=lookup(scene, row, "Bake (ms)")).number_format = "0.0"
        ws.cell(row=row, column=c_vb, value=lookup_vram(scene, row, "VRAM after bake delta (MiB)")).number_format = "#,##0.0"
        ws.cell(row=row, column=c_vr, value=lookup_vram(scene, row, "VRAM during render delta (MiB)")).number_format = "#,##0.0"
        ws.cell(row=row, column=c_pool, value=lookup(scene, row, "Pool slots used")).number_format = "#,##0"
        ws.cell(row=row, column=c_drop, value=lookup(scene, row, "Dropped bricks")).number_format = "#,##0"
    style_body(ws, DETAIL_FIRST, last, 1, len(heads))
    for row in range(DETAIL_FIRST, last + 1):
        ws.cell(row=row, column=1).font = f_bold
    for i, w in enumerate([18, 58, 13] + [12] * poses + [12, 12, 10, 13, 14, 12, 11], 1):
        ws.column_dimensions[L(i)].width = w
    ws.freeze_panes = ws.cell(row=DETAIL_FIRST, column=2)
    pool = meta.get("brickPoolDim")
    ws.cell(row=last + 1, column=1, value=(
        "Pool slots used / dropped bricks are read after the bake, only for versions that report them (v6 and later). "
        + (f"Pool capacity: {pool[0] * pool[1] * pool[2]:,} bricks ({'x'.join(map(str, pool))})." if pool else ""))).font = f_note

    cats = Reference(ws, min_col=1, min_row=DETAIL_FIRST, max_row=last)
    ar = last + 3
    bar_chart(ws, "Raymarch time per camera view (lower is better)", "GPU time (ms)",
              [Reference(ws, min_col=c_p0, max_col=c_p0 + poses - 1, min_row=hdr, max_row=last)], cats, f"A{ar}", w=20)
    bar_chart(ws, f"Speedup vs {baseline} (higher is better)", "x faster",
              [Reference(ws, min_col=c_speed, min_row=hdr, max_row=last)], cats, f"D{ar}", labels=True, w=17,
              numfmt='0.0"x"')
    bar_chart(ws, "Bake time (lower is better)", "Bake (ms)",
              [Reference(ws, min_col=c_bake, min_row=hdr, max_row=last)], cats, f"A{ar + 18}", labels=True, w=20,
              numfmt="0")
    bar_chart(ws, "GPU memory (lower is better)", "VRAM (MiB)",
              [Reference(ws, min_col=c_vb, max_col=c_vr, min_row=hdr, max_row=last)], cats, f"D{ar + 18}",
              labels=True, w=22, numfmt="#,##0")
    scene_cells[scene] = {"sheet": r["short"], "first": DETAIL_FIRST, "versions": [v["id"] for v in run_versions],
                          "avg": L(c_avg), "bake": L(c_bake), "vr": L(c_vr)}

    # ---- per-frame samples for this scene
    fs = wb.create_sheet(f"{r['short']} frames")
    fs["A1"] = f"{scene}: GPU time of the raymarch pass per measured frame (ms)"
    fs["A1"].font = f_bold
    fs.cell(row=3, column=1, value="Frame")
    col, series = 2, []
    by_name = {row[0]: row for row in r["rows"]}
    for p in range(poses):
        for v in run_versions:
            rec = by_name.get(f"{v['id']} | Raymarch @pose{p} (ms)")
            if not rec:
                continue
            samples = [float(x) for x in rec[7:] if x != ""]
            fs.cell(row=3, column=col, value=f"{v['id']} view {p}")
            for i, s in enumerate(samples):
                fs.cell(row=4 + i, column=col, value=s).number_format = "0.000"
            series.append((p, col, len(samples)))
            col += 1
    n = max((k for *_, k in series), default=0)
    for i in range(n):
        fs.cell(row=4 + i, column=1, value=i + 1)
    style_header(fs, 3, 1, col - 1)
    style_body(fs, 4, 3 + n, 1, col - 1)
    fs.column_dimensions["A"].width = 8
    for c in range(2, col):
        fs.column_dimensions[L(c)].width = 15
    fs.freeze_panes = "B4"
    for p in range(poses):
        ch = LineChart()
        ch.title = f"{scene}: frame time per frame, camera view {p}"
        ch.y_axis.title, ch.x_axis.title = "GPU time (ms)", "Measured frame"
        ch.height, ch.width = 9, 20
        for (pp, c, k) in series:
            if pp == p:
                ch.add_data(Reference(fs, min_col=c, min_row=3, max_row=3 + k), titles_from_data=True)
        ch.set_categories(Reference(fs, min_col=1, min_row=4, max_row=3 + n))
        for s in ch.series:
            s.smooth = False
        ch.x_axis.delete = ch.y_axis.delete = False
        ch.x_axis.tickLblSkip = 25
        ch.legend.position = "b"
        no_overlay(ch)
        fs.add_chart(ch, f"{L(col + 1)}{3 + p * 19}")

# ---------------------------------------------------------------- Summary (cross-scene)
sm = wb.create_sheet("Summary", 0)
sm["A1"] = "Raymarcher version comparison"
sm["A1"].font = f_title
m0 = runs[0]["meta"]
extra = ""
if "brickPoolDim" in m0:
    extra += f", brick pool {'x'.join(map(str, m0['brickPoolDim']))} for v3+"
if "bakeBudgetMiB" in m0:
    extra += f", bake scratch {m0['bakeBudgetMiB']} MiB for v6+"
sm["A2"] = (f"{m0['glRenderer'].split('/')[0]}, {m0['renderSize'][0]}x{m0['renderSize'][1]}, volume "
            f"{'x'.join(map(str, m0['volumeResolution']))} over {m0['worldMin'][0]:g}..{m0['worldMax'][0]:g}, "
            f"{m0['maxSteps']} max steps{extra}. Runs: " + ", ".join(r["dir"] for r in runs))
sm["A2"].font = f_note

scenes = [r["scene"] for r in runs]
blocks = [("Raymarch avg (ms)", "avg", "0.000"), ("Bake (ms)", "bake", "0.0"),
          ("VRAM while rendering (MiB)", "vr", "#,##0.0")]
hdr1, hdr2, first = 4, 5, 6
sm.cell(row=hdr1, column=1, value="Version")
sm.cell(row=hdr1, column=2, value="Source commit")
col = 3
block_cols = {}
for title, key, fmt in blocks:
    sm.cell(row=hdr1, column=col, value=title)
    sm.merge_cells(start_row=hdr1, start_column=col, end_row=hdr1, end_column=col + len(scenes) - 1)
    for j, sc in enumerate(scenes):
        sm.cell(row=hdr2, column=col + j, value=SHORT.get(sc, sc))
    block_cols[key] = (col, fmt)
    col += len(scenes)
sm.merge_cells(start_row=hdr1, start_column=1, end_row=hdr2, end_column=1)
sm.merge_cells(start_row=hdr1, start_column=2, end_row=hdr2, end_column=2)
style_header(sm, hdr1, 1, col - 1, height=20)
style_header(sm, hdr2, 1, col - 1, height=18)
last = first + len(versions) - 1
for i, vid in enumerate(versions):
    row = first + i
    sm.cell(row=row, column=1, value=vid)
    sm.cell(row=row, column=2, value=info[vid]["sourceCommit"])
    for key, (c0, fmt) in block_cols.items():
        for j, sc in enumerate(scenes):
            sc_info = scene_cells[sc]
            cell = sm.cell(row=row, column=c0 + j)
            if vid in sc_info["versions"]:
                src_row = sc_info["first"] + sc_info["versions"].index(vid)
                ref = f"'{sc_info['sheet']}'!{sc_info[key]}{src_row}"
                cell.value = f"=IF({ref}=\"\",\"\",{ref})"
            else:
                cell.value = ""
            cell.number_format = fmt
style_body(sm, first, last, 1, col - 1, font=f_link)
for row in range(first, last + 1):
    sm.cell(row=row, column=1).font = f_bold
    sm.cell(row=row, column=2).font = f_body
sm.column_dimensions["A"].width = 18
sm.column_dimensions["B"].width = 13
for c in range(3, col):
    sm.column_dimensions[L(c)].width = 11
sm.freeze_panes = sm.cell(row=first, column=2)

notes = [
    "Notes",
    "Green cells link to the per-scene sheets (Common, Full, Terrain), which look the values up in Raw Data. Blank = "
    "not measured: v0 has no bake, and v0/v1 cannot render terrain so they are skipped on Terrain_test.",
    "Times are GPU timestamps around the raymarch pass only (per-frame dynamic re-baking of v6+ is outside it) and "
    "around Bake; values are means over all measured frames of all camera views.",
    "VRAM is the GL_NVX_gpu_memory_info used-memory delta against a reading taken with no raymarcher loaded; it is "
    "GPU-wide, so small differences are noise. Readings below 0 (noise around a true value of 0, e.g. v0, which has no "
    "volume) are shown as 0 in the tables and charts; Raw Data keeps the measured values.",
    "Same settings for every version that has them: brick pool size (v3+) and bake scratch budget (v6+), see Run "
    "Settings. The pool is allocated up front, so it is a fixed part of every sparse version's memory.",
    "v8 keeps its 4 LOD levels; its finest level covers the same box at the same voxel size as the other versions, "
    "the coarser levels extend 2.25x further each, and the levels do not follow the camera during the benchmark.",
    "Only v7+ shades raymarched objects with materials and the scene's lights; older versions render the same "
    "geometry in flat colors. Rasterized meshes and lights are drawn identically for every version.",
    "Terrain differs per version (v6: Perlin noise fix, v7+: terraced mesas), so Terrain numbers compare techniques "
    "on different terrain shapes. v8's coarser levels also render the terrain far beyond the +-30 box (to the "
    "horizon), so on Terrain it draws far more than the other versions and its time and pool use are not comparable.",
    "On Common and Full every version draws the same picture; there v8 is about 4x slower than v7, probably the "
    "cost of sampling several LOD levels per step and of rays crossing the coarse levels beyond the +-30 box.",
]
nr = last + 2
for i, t in enumerate(notes):
    sm.cell(row=nr + i, column=1, value=t).font = f_bold if i == 0 else f_note

cats = Reference(sm, min_col=1, min_row=first, max_row=last)
ar = nr + len(notes) + 1
c_avg0, c_bake0, c_vr0 = block_cols["avg"][0], block_cols["bake"][0], block_cols["vr"][0]
bar_chart(sm, "Average raymarch time per scene (lower is better)", "GPU time (ms)",
          [Reference(sm, min_col=c_avg0, max_col=c_avg0 + len(scenes) - 1, min_row=hdr2, max_row=last)],
          cats, f"A{ar}", w=22, h=9)
bar_chart(sm, "Bake time per scene (lower is better)", "Bake (ms)",
          [Reference(sm, min_col=c_bake0, max_col=c_bake0 + len(scenes) - 1, min_row=hdr2, max_row=last)],
          cats, f"I{ar}", w=22, h=9)
bar_chart(sm, "GPU memory while rendering per scene (lower is better)", "VRAM (MiB)",
          [Reference(sm, min_col=c_vr0, max_col=c_vr0 + len(scenes) - 1, min_row=hdr2, max_row=last)],
          cats, f"A{ar + 19}", w=22, h=9)
if "Benchmark_full" in scene_cells:
    j = scenes.index("Benchmark_full")
    bar_chart(sm, "Raymarch time on the full scene (materials, raster meshes, lights)", "GPU time (ms)",
              [Reference(sm, min_col=c_avg0 + j, min_row=hdr2, max_row=last)], cats, f"I{ar + 19}",
              labels=True, w=22, h=9, numfmt="0.00")

# ---------------------------------------------------------------- Run Settings
rs = wb.create_sheet("Run Settings")
rs.append(["Setting"] + [r["dir"] for r in runs])


def row_for(label, fn):
    rs.append([label] + [fn(r["meta"]) for r in runs])


row_for("Scene", lambda m: m["scene"])
row_for("GPU", lambda m: m["glRenderer"])
row_for("OpenGL", lambda m: m["glVersion"])
row_for("Engine commit", lambda m: m["gitHash"])
row_for("Render size", lambda m: f"{m['renderSize'][0]} x {m['renderSize'][1]}")
row_for("Volume resolution", lambda m: " x ".join(map(str, m["volumeResolution"])))
row_for("World bounds", lambda m: f"{tuple(m['worldMin'])} to {tuple(m['worldMax'])}")
row_for("Brick pool size (bricks, v3+)", lambda m: " x ".join(map(str, m["brickPoolDim"])) if "brickPoolDim" in m else "each version's default")
row_for("Bake scratch budget (MiB, v6+)", lambda m: m.get("bakeBudgetMiB", "each version's default"))
row_for("Max steps", lambda m: m["maxSteps"])
row_for("Max distance", lambda m: m["maxDist"])
row_for("Surface distance", lambda m: round(m["surfDist"], 6))
row_for("Warmup frames per view", lambda m: m["warmupFramesPerPose"])
row_for("Measured frames per view", lambda m: m["measuredFramesPerPose"])
row_for("Bake repeats", lambda m: m["bakeRepeats"])
row_for("Skipped versions", lambda m: ", ".join(v["id"] for v in m["versions"] if v["skipped"]) or "none")
for p in range(max(len(r["meta"]["poses"]) for r in runs)):
    row_for(f"Camera view {p}", lambda m, p=p: (f"pos {tuple(m['poses'][p]['position'])}, rot "
                                                 f"{tuple(m['poses'][p]['rotation'])}") if p < len(m["poses"]) else "")
row_for("Timing", lambda m: m["timing"])
style_header(rs, 1, 1, len(runs) + 1, height=18)
style_body(rs, 2, rs.max_row, 1, len(runs) + 1)
rs.column_dimensions["A"].width = 30
for i in range(len(runs)):
    rs.column_dimensions[L(2 + i)].width = 48
for rr in range(2, rs.max_row + 1):
    for c in range(2, len(runs) + 2):
        rs.cell(row=rr, column=c).alignment = Alignment(horizontal="left", vertical="top", wrap_text=True)

wb.save(out_path)
print("saved", out_path, "| scenes:", scenes, "| versions:", versions)
