#!/usr/bin/env python3
"""
Parametric 3D-printable ultra-slim snap-fit enclosure for the
Xbox Nano BLE-to-XInput Bridge (bare nice!nano v2.0, NO screen / zero soldering).

Uses Manifold3D exact CSG kernel to guarantee 100% watertight, manifold STLs
ready for direct slicing (zero supports required).
"""

import math
import os
import numpy as np
import manifold3d as m3d
import trimesh
from PIL import Image, ImageDraw

OUT_DIR = os.path.dirname(os.path.abspath(__file__))

# ---------------- Parametric Dimensions (mm) ----------------
WALL = 2.0
FLOOR_H = 1.4
ROOF_H = 1.6
CHAMFER = 1.1
CORNER_R = 3.6

# nice!nano v2.0 (33.02 x 17.78 x 1.6 mm, mid-mount USB-C 3.2 mm total)
NANO_L = 33.45
NANO_W = 18.25
NANO_STANDOFF_H = 1.3  # clears SMD components whether mounted face-up or face-down
NANO_PCB_H = 1.6

# Interior cavity (compact: 33.45 mm PCB + 3.55 mm rear flex-latch space)
INNER_L = 37.0
INNER_W = 20.6
OUTER_L = INNER_L + 2.0 * WALL   # 41.0 mm
OUTER_W = INNER_W + 2.0 * WALL   # 24.6 mm

# Z stack-up (ultra-slim 10.6 mm total height)
Z_NANO_BOT = FLOOR_H + NANO_STANDOFF_H               # 2.7
Z_NANO_TOP = Z_NANO_BOT + NANO_PCB_H                 # 4.3
Z_LID_INNER = 9.0                                    # 4.7 mm clearance above PCB
TOTAL_H = Z_LID_INNER + ROOF_H                       # 10.6 mm
SEAM_Z = 7.8                                         # Bottom tray 7.8 mm, top lid 2.8 mm

# Snap-fit parameters (sit cleanly above nice!nano at Z > 4.9 mm)
CLEARANCE = 0.25
SNAP_X_POS = (-9.0, 9.0)
SNAP_W = 6.0
SNAP_T = 1.15
SNAP_BUMP = 0.50
SNAP_Z_CENTER = 5.95
SNAP_BOTTOM_Z = 5.05

CIRCLE_SEGS = 48


def rounded_rect_pts(w, h, r, segs=CIRCLE_SEGS):
    r = min(r, w / 2.0 - 1e-4, h / 2.0 - 1e-4)
    pts = []
    n = max(4, segs // 4)
    corners = [
        (w / 2.0 - r, h / 2.0 - r, 0.0, math.pi / 2.0),
        (-w / 2.0 + r, h / 2.0 - r, math.pi / 2.0, math.pi),
        (-w / 2.0 + r, -h / 2.0 + r, math.pi, 1.5 * math.pi),
        (w / 2.0 - r, -h / 2.0 + r, 1.5 * math.pi, 2.0 * math.pi),
    ]
    for cx, cy, a0, a1 in corners:
        for i in range(n + 1):
            a = a0 + (a1 - a0) * (i / n)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


def rounded_box(lx, ly, lz, r):
    cs = m3d.CrossSection([rounded_rect_pts(lx, ly, r)])
    return m3d.Manifold.extrude(cs, lz)


def chamfered_rounded_box(lx, ly, lz, r, ch_bot=0.0, ch_top=0.0):
    slices = []
    if ch_bot > 0.0:
        slices.append((0.0, lx - 2 * ch_bot, ly - 2 * ch_bot, max(0.6, r - ch_bot)))
        slices.append((ch_bot, lx, ly, r))
    else:
        slices.append((0.0, lx, ly, r))

    if ch_top > 0.0:
        slices.append((lz - ch_top, lx, ly, r))
        slices.append((lz, lx - 2 * ch_top, ly - 2 * ch_top, max(0.6, r - ch_top)))
    else:
        slices.append((lz, lx, ly, r))

    parts = []
    for i in range(len(slices) - 1):
        z0, w0, h0, r0 = slices[i]
        z1, w1, h1, r1 = slices[i + 1]
        if z1 <= z0 + 1e-6:
            continue
        cs0 = m3d.CrossSection([rounded_rect_pts(w0, h0, r0)])
        cs1 = m3d.CrossSection([rounded_rect_pts(w1, h1, r1)])
        m0 = m3d.Manifold.extrude(cs0, 0.02).translate((0, 0, z0))
        m1 = m3d.Manifold.extrude(cs1, 0.02).translate((0, 0, z1 - 0.02))
        parts.append(m3d.Manifold.hull(m0 + m1))
    res = parts[0]
    for p in parts[1:]:
        res = res + p
    return res


def box_at(x0, x1, y0, y1, z0, z1):
    return m3d.Manifold.cube((x1 - x0, y1 - y0, z1 - z0)).translate((x0, y0, z0))


def build_bottom_tray():
    outer = chamfered_rounded_box(OUTER_L, OUTER_W, SEAM_Z, CORNER_R, ch_bot=CHAMFER, ch_top=0.0)

    inner_r = max(1.2, CORNER_R - WALL)
    cavity = rounded_box(INNER_L, INNER_W, SEAM_Z - FLOOR_H + 1.0, inner_r)
    cavity = cavity.translate((0.0, 0.0, FLOOR_H))
    tray = outer - cavity

    # --- nice!nano v2.0 smooth drop-in cradle (flush against front -X wall) ---
    nano_x0 = -INNER_L / 2.0
    nano_x1 = nano_x0 + NANO_L
    nano_y0 = -NANO_W / 2.0
    nano_y1 = NANO_W / 2.0

    # Side cradle rails stop below snap arms (rail_h = 4.6 mm < SNAP_BOTTOM_Z = 5.05 mm)
    rail_h = Z_NANO_TOP + 0.35
    tray = tray + box_at(nano_x0, nano_x1 + 1.4, -INNER_W / 2.0 - 0.2, nano_y0, FLOOR_H - 0.2, rail_h)
    tray = tray + box_at(nano_x0, nano_x1 + 1.4, nano_y1, INNER_W / 2.0 + 0.2, FLOOR_H - 0.2, rail_h)

    # Solid rear back-stop wall behind nice!nano (absorbs USB-C insertion force,
    # no fragile vertical print clips!)
    tray = tray + box_at(nano_x1, nano_x1 + 1.8, -NANO_W / 2.0, NANO_W / 2.0, FLOOR_H - 0.2, rail_h)

    # 4 corner PCB standoffs (1.3 mm tall, clears SMD components in either orientation)
    ledge_w = 1.5
    ledge_l = 4.2
    for lx0 in (nano_x0 + 1.0, nano_x1 - 1.0 - ledge_l):
        tray = tray + box_at(lx0, lx0 + ledge_l, nano_y0 - 0.2, nano_y0 + ledge_w, FLOOR_H - 0.2, Z_NANO_BOT)
        tray = tray + box_at(lx0, lx0 + ledge_l, nano_y1 - ledge_w, nano_y1 + 0.2, FLOOR_H - 0.2, Z_NANO_BOT)

    # --- Crisp tailored USB-C cutout on front (-X) wall (10.0 x 4.2 mm, R=1.6 mm) ---
    usbc_w = 10.0
    usbc_h = 4.2
    usbc_r = 1.6
    usbc_z_mid = Z_NANO_BOT + NANO_PCB_H / 2.0
    usbc_cs = m3d.CrossSection([rounded_rect_pts(usbc_w, usbc_h, usbc_r)])
    usbc_slot = m3d.Manifold.extrude(usbc_cs, WALL + 3.0)
    usbc_slot = usbc_slot.rotate((90.0, 0.0, 90.0)).translate((-OUTER_L / 2.0 - 1.5, 0.0, usbc_z_mid))
    tray = tray - usbc_slot

    # --- 4 tight, flush-locking snap-fit detent grooves on +/-Y inner walls ---
    det_w = SNAP_W + 0.5
    det_d = SNAP_BUMP + 0.10
    det_z_top = SNAP_Z_CENTER + 0.45
    det_z_bot = SNAP_Z_CENTER - 0.55
    top_ramp = 0.30
    bot_ramp = det_d
    for sx in SNAP_X_POS:
        for side in (-1.0, 1.0):
            y_wall = side * (INNER_W / 2.0)
            y_deep = side * (INNER_W / 2.0 + det_d)
            y_in = side * (INNER_W / 2.0 - 0.5)
            if side > 0:
                poly = [
                    (y_in,   det_z_bot - bot_ramp),
                    (y_wall, det_z_bot - bot_ramp),
                    (y_deep, det_z_bot),
                    (y_deep, det_z_top),
                    (y_wall, det_z_top + top_ramp),
                    (y_in,   det_z_top + top_ramp),
                ]
            else:
                poly = [
                    (y_wall, det_z_bot - bot_ramp),
                    (y_in,   det_z_bot - bot_ramp),
                    (y_in,   det_z_top + top_ramp),
                    (y_wall, det_z_top + top_ramp),
                    (y_deep, det_z_top),
                    (y_deep, det_z_bot),
                ]
            cs = m3d.CrossSection([poly])
            groove = m3d.Manifold.extrude(cs, det_w).translate((0.0, 0.0, -det_w / 2.0))
            groove = groove.rotate((90.0, 0.0, 90.0)).translate((sx, 0.0, 0.0))
            tray = tray - groove

    # --- Crisp chamfered status-LED viewport directly over face-down nice!nano blue LED ---
    # Calibrated to sub-mm from straight-on hardware photo:
    # 10.3 mm from outer USB-C face (X=-10.2), 4.9 mm toward 006/008 pin row (+Y).
    led_x = -INNER_L / 2.0 + 8.3  # -10.2 mm
    led_y = 4.9
    led_hole = m3d.Manifold.cylinder(FLOOR_H + 1.0, 1.15, 1.15, 32)
    led_hole = led_hole.translate((led_x, led_y, -0.5))
    # Build-plate 45-deg chamfer (narrows as Z rises -> 100% support-free)
    led_chamf = m3d.Manifold.cylinder(0.65, 1.75, 1.15, 32)
    led_chamf = led_chamf.translate((led_x, led_y, -0.05))
    tray = tray - led_hole - led_chamf

    # --- Fingernail pry notch on back (+X) seam ---
    tray = tray - box_at(OUTER_L / 2.0 - 0.9, OUTER_L / 2.0 + 1.0, -3.0, 3.0, SEAM_Z - 1.0, SEAM_Z + 0.5)

    return tray


def build_top_lid():
    lid_outer_h = TOTAL_H - SEAM_Z  # 2.8 mm

    outer = chamfered_rounded_box(OUTER_L, OUTER_W, lid_outer_h, CORNER_R, ch_bot=0.0, ch_top=CHAMFER)
    outer = outer.translate((0.0, 0.0, SEAM_Z))

    inner_r = max(1.2, CORNER_R - WALL)
    cavity = rounded_box(INNER_L, INNER_W, Z_LID_INNER - SEAM_Z + 1.0, inner_r)
    cavity = cavity.translate((0.0, 0.0, SEAM_Z - 1.0))
    lid = outer - cavity

    # --- 4 Integral PCB Hold-Down Clamping Posts (sandwiches bare nice!nano flat) ---
    # Sits over outer pin-pad edges (Y = +/-6.8..8.5 mm, outside center SMD area & inside
    # cradle rails), stopping 0.20 mm above Z_NANO_TOP so USB-C unplugging never lifts PCB.
    clamp_z0 = Z_NANO_TOP + 0.20
    for cx0, cx1 in ((-12.0, -8.0), (9.5, 13.5)):
        lid = lid + box_at(cx0, cx1, -8.5, -6.8, clamp_z0, Z_LID_INNER + 0.2)
        lid = lid + box_at(cx0, cx1,  6.8,  8.5, clamp_z0, Z_LID_INNER + 0.2)

    # --- 4 Compliant Cantilever Snap-Fit Tabs ---
    for sx in SNAP_X_POS:
        for side in (-1.0, 1.0):
            y_outer = side * (INNER_W / 2.0 - CLEARANCE)
            y_inner = side * (INNER_W / 2.0 - CLEARANCE - SNAP_T)
            y0, y1 = min(y_inner, y_outer), max(y_inner, y_outer)

            arm = box_at(sx - SNAP_W / 2.0, sx + SNAP_W / 2.0, y0, y1, SNAP_BOTTOM_Z, Z_LID_INNER + 0.2)

            y_tip = side * (INNER_W / 2.0 - CLEARANCE + SNAP_BUMP)
            tooth_h = 0.80
            if side > 0:
                t_poly = [
                    (y_outer - 0.2, SNAP_Z_CENTER - tooth_h / 2.0 - SNAP_BUMP),
                    (y_outer,       SNAP_Z_CENTER - tooth_h / 2.0 - SNAP_BUMP),
                    (y_tip,         SNAP_Z_CENTER - tooth_h / 2.0),
                    (y_tip,         SNAP_Z_CENTER + tooth_h / 2.0),
                    (y_outer,       SNAP_Z_CENTER + tooth_h / 2.0 + SNAP_BUMP),
                    (y_outer - 0.2, SNAP_Z_CENTER + tooth_h / 2.0 + SNAP_BUMP),
                ]
            else:
                t_poly = [
                    (y_outer,       SNAP_Z_CENTER - tooth_h / 2.0 - SNAP_BUMP),
                    (y_outer + 0.2, SNAP_Z_CENTER - tooth_h / 2.0 - SNAP_BUMP),
                    (y_outer + 0.2, SNAP_Z_CENTER + tooth_h / 2.0 + SNAP_BUMP),
                    (y_outer,       SNAP_Z_CENTER + tooth_h / 2.0 + SNAP_BUMP),
                    (y_tip,         SNAP_Z_CENTER + tooth_h / 2.0),
                    (y_tip,         SNAP_Z_CENTER - tooth_h / 2.0),
                ]
            t_cs = m3d.CrossSection([t_poly])
            tooth = m3d.Manifold.extrude(t_cs, SNAP_W).translate((0.0, 0.0, -SNAP_W / 2.0))
            tooth = tooth.rotate((90.0, 0.0, 90.0)).translate((sx, 0.0, 0.0))

            lid = lid + arm + tooth

    # --- Short front & back alignment lip tabs ---
    align_z0 = SEAM_Z - 1.5
    align_t = 1.0
    x_front = -INNER_L / 2.0 + CLEARANCE
    x_back = INNER_L / 2.0 - CLEARANCE
    lid = lid + box_at(x_front, x_front + align_t, -7.8, -5.2, align_z0, Z_LID_INNER + 0.2)
    lid = lid + box_at(x_front, x_front + align_t,  5.2,  7.8, align_z0, Z_LID_INNER + 0.2)
    lid = lid + box_at(x_back - align_t, x_back, -4.0,  4.0, align_z0, Z_LID_INNER + 0.2)

    return lid


def manifold_to_trimesh(man):
    mesh = man.to_mesh()
    verts = np.asarray(mesh.vert_properties)[:, :3]
    faces = np.asarray(mesh.tri_verts)
    return trimesh.Trimesh(vertices=verts, faces=faces, process=False)


def render_preview(bottom_tm, top_tm, out_png):
    W, H = 1280, 740
    img = Image.new("RGB", (W, H), (245, 247, 250))
    draw = ImageDraw.Draw(img)

    panels = [
        ("1. Slim Dongle Assembled (41.0 x 24.6 x 10.6 mm, Smooth Cover)",
         [(bottom_tm, (70, 82, 98)), (top_tm, (135, 152, 175))],
         (0, 0, 640, 370), 32, -130, 10.0),
        ("2. Exploded Assembly (Snap-Fit Alignment)",
         [(bottom_tm, (70, 82, 98)),
          (top_tm.copy().apply_translation((0, 0, 10.0)), (135, 152, 175))],
         (640, 0, 1280, 370), 26, -135, 8.8),
        ("3. Tray Interior (nice!nano face-down cradle + LED port + USB-C)",
         [(bottom_tm, (70, 82, 98))],
         (0, 370, 640, 740), 42, -50, 10.0),
        ("4. Smooth Cover Print Orientation (4 snap tabs + 4 PCB clamps)",
         [(top_tm.copy().apply_transform(trimesh.transformations.rotation_matrix(math.pi, [1, 0, 0]))
           .apply_translation((0, 0, TOTAL_H)), (135, 152, 175))],
         (640, 370, 1280, 740), 40, -130, 10.0),
    ]

    light_dir = np.array([0.35, -0.45, 0.82])
    light_dir /= np.linalg.norm(light_dir)

    for title, items, (px0, py0, px1, py1), elev_deg, azim_deg, scale in panels:
        cx, cy = (px0 + px1) / 2.0, (py0 + py1) / 2.0 + 18
        draw.rectangle([px0 + 6, py0 + 6, px1 - 6, py1 - 6], fill=(255, 255, 255), outline=(215, 220, 230))
        draw.text((px0 + 16, py0 + 14), title, fill=(30, 40, 55))

        az = math.radians(azim_deg)
        el = math.radians(elev_deg)
        cam_dir = np.array([math.cos(el) * math.cos(az),
                            math.cos(el) * math.sin(az),
                            math.sin(el)])
        world_up = np.array([0.0, 0.0, 1.0])
        right = np.cross(world_up, cam_dir)
        right /= np.linalg.norm(right)
        up = np.cross(cam_dir, right)

        tris = []
        for tm, base_rgb in items:
            V = tm.vertices
            F = tm.faces
            v0 = V[F[:, 0]]
            v1 = V[F[:, 1]]
            v2 = V[F[:, 2]]
            normals = np.cross(v1 - v0, v2 - v0)
            lens = np.linalg.norm(normals, axis=1, keepdims=True)
            normals = normals / np.maximum(lens, 1e-9)
            vis = (normals @ cam_dir) > -0.02
            u = V @ right
            v = V @ up
            d = V @ cam_dir
            d_avg = (d[F[:, 0]] + d[F[:, 1]] + d[F[:, 2]]) / 3.0
            shade = np.clip(0.32 + 0.68 * np.maximum(0.0, normals @ light_dir), 0.2, 1.0)
            for idx in np.where(vis)[0]:
                s = shade[idx]
                col = (int(base_rgb[0] * s), int(base_rgb[1] * s), int(base_rgb[2] * s))
                a, b, c = F[idx]
                p0 = (cx + u[a] * scale, cy - v[a] * scale)
                p1 = (cx + u[b] * scale, cy - v[b] * scale)
                p2 = (cx + u[c] * scale, cy - v[c] * scale)
                tris.append((d_avg[idx], (p0, p1, p2), col))

        tris.sort(key=lambda t: t[0])
        for _, pts, col in tris:
            draw.polygon(pts, fill=col)

    img.save(out_png)


def main():
    bottom_m = build_bottom_tray()
    top_m = build_top_lid()

    bottom_tm = manifold_to_trimesh(bottom_m)
    top_tm = manifold_to_trimesh(top_m)

    top_print_m = top_m.rotate((180.0, 0.0, 0.0)).translate((0.0, 0.0, TOTAL_H))
    top_print_tm = manifold_to_trimesh(top_print_m)

    assert bottom_tm.is_watertight, "Slim bottom mesh is NOT watertight!"
    assert top_print_tm.is_watertight, "Slim top mesh is NOT watertight!"

    bot_path = os.path.join(OUT_DIR, "xbox_nano_bridge_slim_bottom.stl")
    top_path = os.path.join(OUT_DIR, "xbox_nano_bridge_slim_top.stl")
    asm_path = os.path.join(OUT_DIR, "xbox_nano_bridge_slim_assembled_preview.stl")
    png_path = os.path.join(OUT_DIR, "slim_enclosure_preview.png")

    bottom_tm.export(bot_path)
    top_print_tm.export(top_path)
    trimesh.util.concatenate([bottom_tm, top_tm]).export(asm_path)
    render_preview(bottom_tm, top_tm, png_path)

    print(f"OK {bot_path} | watertight={bottom_tm.is_watertight} | extents={np.round(bottom_tm.extents, 2)} mm")
    print(f"OK {top_path} | watertight={top_print_tm.is_watertight} | extents={np.round(top_print_tm.extents, 2)} mm")
    print(f"OK {asm_path}")
    print(f"OK {png_path}")


if __name__ == "__main__":
    main()
