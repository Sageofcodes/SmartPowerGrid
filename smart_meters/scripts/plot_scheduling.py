#!/usr/bin/env python3
"""Render SRTF vs HRRN performance comparison PNG chart from CSV results."""

import csv
import math
import os
import sys
from PIL import Image, ImageDraw, ImageFont


def load_csv(csv_path):
    rows = []
    with open(csv_path, newline="", encoding="utf-8") as fh:
        reader = csv.DictReader(fh)
        for row in reader:
            rows.append(
                {
                    "num_jobs": int(row["num_jobs"]),
                    "srtf_tat": float(row["srtf_avg_turnaround_ms"]),
                    "hrrn_tat": float(row["hrrn_avg_turnaround_ms"]),
                }
            )
    if not rows:
        raise ValueError("CSV contains no benchmark rows")
    return rows


def draw_dashed_line(draw, x0, y0, x1, y1, color, width=1, dash=6, gap=4):
    dx = x1 - x0
    dy = y1 - y0
    dist = math.hypot(dx, dy)
    if dist == 0:
        return
    step = dash + gap
    count = int(dist // step) + 1
    ux = dx / dist
    uy = dy / dist
    for i in range(count):
        start = i * step
        end = min(start + dash, dist)
        draw.line(
            [
                (x0 + ux * start, y0 + uy * start),
                (x0 + ux * end, y0 + uy * end),
            ],
            fill=color,
            width=width,
        )


def render_chart(rows, out_path):
    width, height = 1000, 620
    img = Image.new("RGB", (width, height), (255, 255, 255))
    draw = ImageDraw.Draw(img)

    try:
        title_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 22)
        axis_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 15)
        tick_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 13)
        small_font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 12)
    except OSError:
        title_font = ImageFont.load_default()
        axis_font = title_font
        tick_font = title_font
        small_font = title_font

    left, right = 110, width - 50
    top, bottom = 85, height - 85
    plot_w = right - left
    plot_h = bottom - top

    x_vals = [r["num_jobs"] for r in rows]
    max_x = max(x_vals)
    min_x = 0

    max_y_raw = max(max(r["srtf_tat"], r["hrrn_tat"]) for r in rows)
    y_step = max(50, int(math.ceil((max_y_raw * 1.12) / 5.0 / 50.0) * 50))
    max_y = y_step * 5

    # Title & subtitle
    title = "CPU Scheduling Comparison: SRTF vs HRRN (Meter/Billing Jobs)"
    tb = draw.textbbox((0, 0), title, font=title_font)
    draw.text(((width - (tb[2] - tb[0])) / 2, 22), title, fill=(25, 35, 50), font=title_font)

    # Grid lines & Y ticks
    for i in range(6):
        y_val = i * y_step
        py = bottom - (y_val / max_y) * plot_h
        grid_color = (225, 230, 238) if i > 0 else (60, 70, 85)
        draw.line([(left, py), (right, py)], fill=grid_color, width=2 if i == 0 else 1)
        label = f"{y_val:.0f}"
        lb = draw.textbbox((0, 0), label, font=tick_font)
        draw.text((left - 12 - (lb[2] - lb[0]), py - (lb[3] - lb[1]) / 2), label, fill=(55, 65, 80), font=tick_font)

    # Vertical grid & X ticks
    for x_val in x_vals:
        px = left + ((x_val - min_x) / (max_x - min_x)) * plot_w
        draw.line([(px, top), (px, bottom)], fill=(235, 239, 245), width=1)
        draw.line([(px, bottom), (px, bottom + 6)], fill=(60, 70, 85), width=2)
        label = str(x_val)
        lb = draw.textbbox((0, 0), label, font=tick_font)
        draw.text((px - (lb[2] - lb[0]) / 2, bottom + 10), label, fill=(55, 65, 80), font=tick_font)

    # Axes
    draw.line([(left, top), (left, bottom)], fill=(60, 70, 85), width=2)
    draw.line([(left, bottom), (right, bottom)], fill=(60, 70, 85), width=2)

    # Axis labels
    xlabel = "Number of Meter / Billing Jobs"
    xb = draw.textbbox((0, 0), xlabel, font=axis_font)
    draw.text(((left + right - (xb[2] - xb[0])) / 2, height - 38), xlabel, fill=(30, 40, 55), font=axis_font)

    ylabel_img = Image.new("RGBA", (320, 36), (255, 255, 255, 0))
    ydraw = ImageDraw.Draw(ylabel_img)
    ylabel = "Average Turnaround Time (ms)"
    yb = ydraw.textbbox((0, 0), ylabel, font=axis_font)
    ydraw.text(((320 - (yb[2] - yb[0])) / 2, 6), ylabel, fill=(30, 40, 55), font=axis_font)
    rot = ylabel_img.rotate(90, expand=True)
    img.paste(rot, (18, int((top + bottom - rot.height) / 2)), rot)

    def to_xy(x_val, y_val):
        px = left + ((x_val - min_x) / (max_x - min_x)) * plot_w
        py = bottom - (y_val / max_y) * plot_h
        return (px, py)

    srtf_pts = [to_xy(r["num_jobs"], r["srtf_tat"]) for r in rows]
    hrrn_pts = [to_xy(r["num_jobs"], r["hrrn_tat"]) for r in rows]

    srtf_color = (22, 114, 198)
    hrrn_color = (217, 83, 47)

    for i in range(len(hrrn_pts) - 1):
        draw_dashed_line(draw, hrrn_pts[i][0], hrrn_pts[i][1], hrrn_pts[i + 1][0], hrrn_pts[i + 1][1],
                         hrrn_color, width=3, dash=9, gap=5)
    for i in range(len(srtf_pts) - 1):
        draw.line([srtf_pts[i], srtf_pts[i + 1]], fill=srtf_color, width=3)

    for idx, (pt_s, pt_h) in enumerate(zip(srtf_pts, hrrn_pts)):
        r = 5
        draw.ellipse([pt_h[0] - r, pt_h[1] - r, pt_h[0] + r, pt_h[1] + r], fill=hrrn_color, outline=(255, 255, 255))
        draw.ellipse([pt_s[0] - r, pt_s[1] - r, pt_s[0] + r, pt_s[1] + r], fill=srtf_color, outline=(255, 255, 255))

        if idx >= 2:  # annotate larger points cleanly without crowding low-N points
            h_lbl = f"{rows[idx]['hrrn_tat']:.1f}"
            s_lbl = f"{rows[idx]['srtf_tat']:.1f}"
            draw.text((pt_h[0] - 18, pt_h[1] - 20), h_lbl, fill=hrrn_color, font=small_font)
            draw.text((pt_s[0] - 10, pt_s[1] + 9), s_lbl, fill=srtf_color, font=small_font)

    # Legend box
    lx, ly = left + 25, top + 18
    draw.rectangle([lx, ly, lx + 275, ly + 68], fill=(248, 250, 252), outline=(200, 210, 222), width=1)
    draw.line([(lx + 14, ly + 22), (lx + 46, ly + 22)], fill=srtf_color, width=3)
    draw.ellipse([lx + 26, ly + 18, lx + 34, ly + 26], fill=srtf_color)
    draw.text((lx + 56, ly + 14), "SRTF (Preemptive)", fill=(25, 35, 50), font=tick_font)

    draw_dashed_line(draw, lx + 14, ly + 47, lx + 46, ly + 47, hrrn_color, width=3, dash=8, gap=4)
    draw.ellipse([lx + 26, ly + 43, lx + 34, ly + 51], fill=hrrn_color)
    draw.text((lx + 56, ly + 39), "HRRN (Non-Preemptive)", fill=(25, 35, 50), font=tick_font)

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    img.save(out_path, format="PNG")
    print(f"Generated graph: {out_path}")


def main():
    csv_path = sys.argv[1] if len(sys.argv) > 1 else "results/scheduling_comparison.csv"
    out_path = sys.argv[2] if len(sys.argv) > 2 else "results/scheduling_comparison.png"
    rows = load_csv(csv_path)
    render_chart(rows, out_path)


if __name__ == "__main__":
    main()
