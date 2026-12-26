#!/usr/bin/env python3
"""
Parametric 3D-printable snap-fit enclosure generator for the
Xbox Nano BLE-to-XInput Bridge (nice!nano v2.0 + nice!view, stacked).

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
FLOOR_H = 1.6
ROOF_H = 1.6
CHAMFER = 1.2
CORNER_R = 3.6

# nice!nano v2.0 (33.02 x 17.78 x 1.6 mm, mid-mount USB-C 3.2 mm total)
NANO_L = 33.45  # smooth drop-in (+0.43 mm total clearance)
NANO_W = 18.25  # smooth drop-in (+0.47 mm total clearance, zero rattle)
NANO_STANDOFF_H = 1.3  # clears downward-facing SMD components (~1.0-1.2 mm)
NANO_PCB_H = 1.6

# Wire cavity between nice!nano top and nice!view underside components
# (Keeps SEAM_Z = 13.1 mm identical to mate with existing top lid!)
WIRE_GAP = 8.2

# nice!view (36.0 x 14.0 x 2.9 mm total: 1.0 bottom comps + 1.0 PCB + 0.9 glass)
VIEW_L = 36.8   # includes +0.8 mm V-cut & flex wrap clearance
VIEW_W = 14.7   # includes +0.7 mm V-cut clearance for effortless drop-in
VIEW_TOTAL_H = 2.9
HEADER_AT_USBC_END = True  # 5-pin header at -X (USB-C) end

# Active screen window (calibrated on real nice!view hardware for symmetric L/R bezel)
WIN_L = 26.6
WIN_W = 11.4
WIN_X_OFFSET = 0.15 if HEADER_AT_USBC_END else -0.15

# Interior cavity
INNER_L = 38.6
INNER_W = 20.6
OUTER_L = INNER_L + 2.0 * WALL   # 42.6 mm
OUTER_W = INNER_W + 2.0 * WALL   # 24.6 mm

# Z stack-up
Z_NANO_BOT = FLOOR_H + NANO_STANDOFF_H               # 2.4
Z_NANO_TOP = Z_NANO_BOT + NANO_PCB_H                 # 4.0
Z_VIEW_BOT = Z_NANO_TOP + WIRE_GAP                   # 12.7
Z_VIEW_TOP = Z_VIEW_BOT + VIEW_TOTAL_H               # 15.6
TOTAL_H = Z_VIEW_TOP + ROOF_H                        # 17.2
SEAM_Z = Z_VIEW_BOT + 0.4                            # 13.1 (keeps lid height = 4.1 mm identical!)

# Snap-fit parameters (keeps exact 3.2 mm below-seam offset to mate with existing top lid!)
CLEARANCE = 0.25
SNAP_X_POS = (-10.0, 10.0)
SNAP_W = 6.0
SNAP_T = 1.15
SNAP_BUMP = 0.55
SNAP_Z_CENTER = SEAM_Z - 3.2                         # 9.9 (exact match for existing top lid!)
SNAP_BOTTOM_Z = SEAM_Z - 4.4                         # 8.7

# Keychain / lanyard loop at +X (opposite USB-C)
INCLUDE_KEYCHAIN = False
LOOP_EXT = 7.2
LOOP_W = 11.0
LOOP_HOLE_D = 4.6
LOOP_H = 5.2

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


def rounded_box(lx, ly, lz, r, center_z=False):
    cs = m3d.CrossSection([rounded_rect_pts(lx, ly, r)])
    m = m3d.Manifold.extrude(cs, lz)
    if center_z:
        m = m.translate((0.0, 0.0, -lz / 2.0))
    return m


def chamfered_rounded_box(lx, ly, lz, r, ch_bot=0.0, ch_top=0.0):
    """Rounded box with 45-degree bottom and/or top chamfers (support-free)."""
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
        p0 = rounded_rect_pts(w0, h0, r0)
        p1 = rounded_rect_pts(w1, h1, r1)
        # Build frustum hull between z0 and z1
        cs0 = m3d.CrossSection([p0])
        cs1 = m3d.CrossSection([p1])
        m0 = m3d.Manifold.extrude(cs0, 0.02).translate((0, 0, z0))
        m1 = m3d.Manifold.extrude(cs1, 0.02).translate((0, 0, z1 - 0.02))
        parts.append(m3d.Manifold.hull(m0 + m1))
    res = parts[0]
    for p in parts[1:]:
        res = res + p
    return res


def box_at(x0, x1, y0, y1, z0, z1):
    return m3d.Manifold.cube((x1 - x0, y1 - y0, z1 - z0)).translate((x0, y0, z0))


def build_keychain_loop():
    """Sleek rounded eyelet protruding from +X back wall."""
    # Tab spans from X = OUTER_L/2 - 2.0 (overlap into back wall) to OUTER_L/2 + LOOP_EXT
    cx = OUTER_L / 2.0 + LOOP_EXT - LOOP_W / 2.0
    cyl_out = m3d.Manifold.cylinder(LOOP_H, LOOP_W / 2.0, LOOP_W / 2.0, CIRCLE_SEGS)
    cyl_out = cyl_out.translate((cx, 0.0, 0.0))
    bridge = box_at(OUTER_L / 2.0 - 2.0, cx, -LOOP_W / 2.0, LOOP_W / 2.0, 0.0, LOOP_H)
    tab = cyl_out + bridge

    # Chamfer bottom outer edge lightly for bed release
    hole = m3d.Manifold.cylinder(LOOP_H + 2.0, LOOP_HOLE_D / 2.0, LOOP_HOLE_D / 2.0, CIRCLE_SEGS)
    hole = hole.translate((cx, 0.0, -1.0))

    # Chamfer top & bottom hole edges (0.5 mm) so lanyard cord never frays
    c_bot = m3d.Manifold.cylinder(0.8, LOOP_HOLE_D / 2.0 + 0.7, LOOP_HOLE_D / 2.0, CIRCLE_SEGS)
    c_bot = c_bot.translate((cx, 0.0, -0.05))
    c_top = m3d.Manifold.cylinder(0.8, LOOP_HOLE_D / 2.0, LOOP_HOLE_D / 2.0 + 0.7, CIRCLE_SEGS)
    c_top = c_top.translate((cx, 0.0, LOOP_H - 0.75))

    return tab - hole - c_bot - c_top


def build_bottom_tray():
    # Outer shell up to SEAM_Z with bottom chamfer
    outer = chamfered_rounded_box(OUTER_L, OUTER_W, SEAM_Z, CORNER_R, ch_bot=CHAMFER, ch_top=0.0)

    # Hollow interior cavity above FLOOR_H
    inner_r = max(1.2, CORNER_R - WALL)
    cavity = rounded_box(INNER_L, INNER_W, SEAM_Z - FLOOR_H + 1.0, inner_r)
    cavity = cavity.translate((0.0, 0.0, FLOOR_H))
    tray = outer - cavity

    # --- nice!nano v2.0 drop-in cradle (flush against front -X wall for USB-C) ---
    nano_x0 = -INNER_L / 2.0
    nano_x1 = nano_x0 + NANO_L
    nano_y0 = -NANO_W / 2.0
    nano_y1 = NANO_W / 2.0

    # Side cradle rails (straight drop-in, no rigid side overhangs!)
    rail_h = Z_NANO_TOP + 0.6
    rail_l = box_at(nano_x0, nano_x1 + 1.6, -INNER_W / 2.0 - 0.2, nano_y0, FLOOR_H - 0.2, rail_h)
    rail_r = box_at(nano_x0, nano_x1 + 1.6, nano_y1, INNER_W / 2.0 + 0.2, FLOOR_H - 0.2, rail_h)
    tray = tray + rail_l + rail_r

    # Solid rear back-stop wall behind nice!nano (absorbs USB-C insertion force,
    # zero fragile vertical clips along FDM layer lines; small center wire notch)
    stop_l = box_at(nano_x1, nano_x1 + 1.8, -NANO_W / 2.0, -3.0, FLOOR_H - 0.2, rail_h)
    stop_r = box_at(nano_x1, nano_x1 + 1.8, 3.0, NANO_W / 2.0, FLOOR_H - 0.2, rail_h)
    stop_mid = box_at(nano_x1, nano_x1 + 1.8, -3.0, 3.0, FLOOR_H - 0.2, Z_NANO_TOP)
    tray = tray + stop_l + stop_r + stop_mid

    # 4 PCB corner support ledges (1.3 mm tall, clears downward-facing SMD components!)
    ledge_w = 1.5
    ledge_l = 4.2
    for lx0 in (nano_x0 + 1.0, nano_x1 - 1.0 - ledge_l):
        tray = tray + box_at(lx0, lx0 + ledge_l, nano_y0 - 0.2, nano_y0 + ledge_w, FLOOR_H - 0.2, Z_NANO_BOT)
        tray = tray + box_at(lx0, lx0 + ledge_l, nano_y1 - ledge_w, nano_y1 + 0.2, FLOOR_H - 0.2, Z_NANO_BOT)

    # --- Crisp tailored USB-C cutout on front (-X) wall ---
    # Sized closely around the 9.0 x 3.2 mm USB-C shell (10.0 x 4.2 mm, R=1.6 mm,
    # ~0.5 mm margin all around) centered at mid-mount USB-C height (Z = 3.7 mm).
    usbc_w = 10.0
    usbc_h = 4.2
    usbc_r = 1.6
    usbc_z_mid = Z_NANO_BOT + NANO_PCB_H / 2.0
    usbc_cs = m3d.CrossSection([rounded_rect_pts(usbc_w, usbc_h, usbc_r)])
    # Extrude along Z, then rotate so axis runs along X
    usbc_slot = m3d.Manifold.extrude(usbc_cs, WALL + 3.0)
    usbc_slot = usbc_slot.rotate((90.0, 0.0, 90.0)).translate((-OUTER_L / 2.0 - 1.5, 0.0, usbc_z_mid))
    tray = tray - usbc_slot

    # --- 4 tight, flush-locking snap-fit detent grooves on +/-Y inner walls ---
    # Matches the existing top lid's snap teeth (flat +/-0.55 mm around SNAP_Z_CENTER,
    # upper 45-deg ramp crossing y_wall at +0.85 mm) with a tight 0.05 mm catch
    # clearance instead of the original 0.55 mm vertical slop.
    det_w = SNAP_W + 0.5
    det_d = SNAP_BUMP + 0.10
    det_z_top = SNAP_Z_CENTER + 0.60   # 2.60 mm below SEAM_Z (0.05 mm above tooth flat!)
    det_z_bot = SNAP_Z_CENTER - 0.70   # 3.90 mm below SEAM_Z
    top_ramp = 0.35                    # steep catch shoulder matching tooth upper ramp
    bot_ramp = det_d                   # clean 45-deg bottom ramp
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

    # --- Subtle blue LED viewport pinhole on +Y wall near USB-C end ---
    led_hole = m3d.Manifold.cylinder(WALL + 2.0, 0.9, 0.9, 24)
    led_hole = led_hole.rotate((90.0, 0.0, 0.0)).translate((-13.5, OUTER_W / 2.0 + 1.0, 4.6))
    tray = tray - led_hole

    # --- Fingernail pry notch on back (+X) seam ---
    pry = box_at(OUTER_L / 2.0 - 0.9, OUTER_L / 2.0 + 1.0, -3.0, 3.0, SEAM_Z - 1.1, SEAM_Z + 0.5)
    tray = tray - pry

    # --- Keychain / lanyard loop on back (+X) wall ---
    if INCLUDE_KEYCHAIN:
        tray = tray + build_keychain_loop()

    return tray


def build_top_lid():
    lid_outer_h = TOTAL_H - SEAM_Z  # 4.1 mm

    # Outer lid cap from Z = SEAM_Z to Z = TOTAL_H with top 45-deg chamfer
    outer = chamfered_rounded_box(OUTER_L, OUTER_W, lid_outer_h, CORNER_R, ch_bot=0.0, ch_top=CHAMFER)
    outer = outer.translate((0.0, 0.0, SEAM_Z))

    # Hollow underside of lid below Z = Z_VIEW_TOP (leaves ROOF_H = 1.6 mm solid roof)
    inner_r = max(1.2, CORNER_R - WALL)
    cavity = rounded_box(INNER_L, INNER_W, Z_VIEW_TOP - SEAM_Z + 1.0, inner_r)
    cavity = cavity.translate((0.0, 0.0, SEAM_Z - 1.0))
    lid = outer - cavity

    # --- Chamfered Display Bezel Window through the top roof ---
    # Inner opening at Z = Z_VIEW_TOP: WIN_L x WIN_W
    # Outer opening at Z = TOTAL_H: expands by +1.1 mm per side (45-deg crisp bezel)
    bezel_exp = 1.1
    w_in = m3d.CrossSection([rounded_rect_pts(WIN_L, WIN_W, 0.8)])
    w_out = m3d.CrossSection([rounded_rect_pts(WIN_L + 2 * bezel_exp, WIN_W + 2 * bezel_exp, 1.4)])
    m_in = m3d.Manifold.extrude(w_in, 0.05).translate((WIN_X_OFFSET, 0.0, Z_VIEW_TOP - 0.5))
    m_mid = m3d.Manifold.extrude(w_in, 0.05).translate((WIN_X_OFFSET, 0.0, Z_VIEW_TOP + 0.35))
    m_out = m3d.Manifold.extrude(w_out, 0.05).translate((WIN_X_OFFSET, 0.0, TOTAL_H + 0.1))
    window_cut = m3d.Manifold.hull(m_in + m_mid) + m3d.Manifold.hull(m_mid + m_out)
    lid = lid - window_cut

    # --- Internal nice!view drop-in retention cradle (on inside roof of lid) ---
    # nice!view PCB sits from Z_VIEW_TOP down to Z_VIEW_BOT (2.9 mm);
    # cradle walls extend 2.2 mm down from Z_VIEW_TOP (to Z = 10.9 mm) so wires exit freely!
    cradle_z0 = Z_VIEW_TOP - 2.2
    cradle_z1 = Z_VIEW_TOP + 0.2
    cradle_t = 1.15
    vx0 = -VIEW_L / 2.0
    vx1 = VIEW_L / 2.0
    vy0 = -VIEW_W / 2.0
    vy1 = VIEW_W / 2.0

    # Side rails (full length along +/-Y edges of nice!view)
    lid = lid + box_at(vx0 - cradle_t, vx1 + cradle_t, vy0 - cradle_t, vy0, cradle_z0, cradle_z1)
    lid = lid + box_at(vx0 - cradle_t, vx1 + cradle_t, vy1, vy1 + cradle_t, cradle_z0, cradle_z1)
    # Short end stops at +/-X (leaving center notched for wire/flex clearance)
    lid = lid + box_at(vx0 - cradle_t, vx0, vy0 - cradle_t, vy0 + 2.4, cradle_z0, cradle_z1)
    lid = lid + box_at(vx0 - cradle_t, vx0, vy1 - 2.4, vy1 + cradle_t, cradle_z0, cradle_z1)
    lid = lid + box_at(vx1, vx1 + cradle_t, vy0 - cradle_t, vy0 + 2.4, cradle_z0, cradle_z1)
    lid = lid + box_at(vx1, vx1 + cradle_t, vy1 - 2.4, vy1 + cradle_t, cradle_z0, cradle_z1)

    # --- 4 Integral PCB Hold-Down Clamping Legs (anti-pivot on USB-C unplug) ---
    # Extend straight down from the nice!view cradle side rails (Y = +/-7.35..8.50 mm)
    # onto the bare rear half of the nice!nano (clear of front 5 solder wires),
    # stopping 0.20 mm above Z_NANO_TOP so the PCB is sandwiched flat when closed.
    clamp_z0 = Z_NANO_TOP + 0.20
    for cx0, cx1 in ((1.0, 5.0), (9.5, 13.0)):
        lid = lid + box_at(cx0, cx1, vy0 - cradle_t, vy0, clamp_z0, cradle_z0 + 0.4)
        lid = lid + box_at(cx0, cx1, vy1, vy1 + cradle_t, clamp_z0, cradle_z0 + 0.4)

    # --- 4 Compliant Cantilever Snap-Fit Tabs (two on +Y, two on -Y) ---
    for sx in SNAP_X_POS:
        for side in (-1.0, 1.0):
            y_outer = side * (INNER_W / 2.0 - CLEARANCE)
            y_inner = side * (INNER_W / 2.0 - CLEARANCE - SNAP_T)
            y0, y1 = (min(y_inner, y_outer), max(y_inner, y_outer))

            # Cantilever arm anchored to lid roof (Z_VIEW_TOP) down to SNAP_BOTTOM_Z
            arm = box_at(sx - SNAP_W / 2.0, sx + SNAP_W / 2.0, y0, y1, SNAP_BOTTOM_Z, Z_VIEW_TOP + 0.2)

            # 45-degree chamfered snap tooth protruding outward into bottom tray's detent
            y_tip = side * (INNER_W / 2.0 - CLEARANCE + SNAP_BUMP)
            tooth_h = 1.1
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

    # --- Short front & back alignment lip tabs (keep lid dead-centered in X) ---
    align_z0 = SEAM_Z - 1.8
    align_t = 1.0
    x_front = -INNER_L / 2.0 + CLEARANCE
    x_back = INNER_L / 2.0 - CLEARANCE
    # Front tabs split left/right to stay clear of USB-C
    lid = lid + box_at(x_front, x_front + align_t, -7.5, -4.5, align_z0, Z_VIEW_TOP + 0.2)
    lid = lid + box_at(x_front, x_front + align_t, 4.5, 7.5, align_z0, Z_VIEW_TOP + 0.2)
    # Back alignment tab
    lid = lid + box_at(x_back - align_t, x_back, -4.0, 4.0, align_z0, Z_VIEW_TOP + 0.2)

    return lid


def manifold_to_trimesh(man):
    mesh = man.to_mesh()
    verts = np.asarray(mesh.vert_properties)[:, :3]
    faces = np.asarray(mesh.tri_verts)
    tm = trimesh.Trimesh(vertices=verts, faces=faces, process=False)
    return tm


def render_preview(bottom_tm, top_tm, out_png):
    """Render clean multi-angle shaded orthographic preview using pure numpy + PIL."""
    W, H = 1280, 740
    img = Image.new("RGB", (W, H), (245, 247, 250))
    draw = ImageDraw.Draw(img)

    # Rotate so +Z is UP on screen (view from above at +35 deg elevation)
    # Camera projection: map world (x, y, z) -> screen (u, v) with depth d (larger = closer)
    panels = [
        ("1. Assembled Enclosure (Top-Front Iso, USB-C + Bezel)",
         [(bottom_tm, (70, 82, 98)), (top_tm, (135, 152, 175))],
         (0, 0, 640, 370), 32, -130, 9.2),
        ("2. Exploded Assembly (Snap-Fit Alignment)",
         [(bottom_tm, (70, 82, 98)),
          (top_tm.copy().apply_translation((0, 0, 12.0)), (135, 152, 175))],
         (640, 0, 1280, 370), 26, -135, 8.0),
        ("3. Bottom Tray Interior (nice!nano cradle, USB-C slot, snap detents)",
         [(bottom_tm, (70, 82, 98))],
         (0, 370, 640, 740), 42, -50, 9.2),
        ("4. Top Lid Print Orientation (upside-down: nice!view cradle + 4 snap tabs)",
         [(top_tm.copy().apply_transform(trimesh.transformations.rotation_matrix(math.pi, [1, 0, 0]))
           .apply_translation((0, 0, TOTAL_H)), (135, 152, 175))],
         (640, 370, 1280, 740), 40, -130, 9.5),
    ]

    light_dir = np.array([0.35, -0.45, 0.82])
    light_dir /= np.linalg.norm(light_dir)

    for title, items, (px0, py0, px1, py1), elev_deg, azim_deg, scale in panels:
        cx, cy = (px0 + px1) / 2.0, (py0 + py1) / 2.0 + 18
        draw.rectangle([px0 + 6, py0 + 6, px1 - 6, py1 - 6], fill=(255, 255, 255), outline=(215, 220, 230))
        draw.text((px0 + 16, py0 + 14), title, fill=(30, 40, 55))

        az = math.radians(azim_deg)
        el = math.radians(elev_deg)
        # Standard camera basis looking toward origin from (az, el) above +Z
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
    print("Building bottom tray...")
    bottom_m = build_bottom_tray()
    print("Building top lid...")
    top_m = build_top_lid()

    bottom_tm = manifold_to_trimesh(bottom_m)
    top_tm = manifold_to_trimesh(top_m)

    # Orient top lid PRINT-READY (upside down, top bezel flat on Z=0 bed!)
    top_print_m = top_m.rotate((180.0, 0.0, 0.0)).translate((0.0, 0.0, TOTAL_H))
    top_print_tm = manifold_to_trimesh(top_print_m)

    assert bottom_tm.is_watertight, "Bottom tray mesh is NOT watertight!"
    assert top_print_tm.is_watertight, "Top lid mesh is NOT watertight!"

    bot_path = os.path.join(OUT_DIR, "xbox_nano_bridge_bottom.stl")
    top_path = os.path.join(OUT_DIR, "xbox_nano_bridge_top.stl")
    asm_path = os.path.join(OUT_DIR, "xbox_nano_bridge_assembled_preview.stl")
    png_path = os.path.join(OUT_DIR, "enclosure_preview.png")

    bottom_tm.export(bot_path)
    top_print_tm.export(top_path)

    assembled_tm = trimesh.util.concatenate([bottom_tm, top_tm])
    assembled_tm.export(asm_path)

    render_preview(bottom_tm, top_tm, png_path)

    print(f"OK {bot_path} | watertight={bottom_tm.is_watertight} | extents={np.round(bottom_tm.extents, 2)} mm")
    print(f"OK {top_path} | watertight={top_print_tm.is_watertight} | extents={np.round(top_print_tm.extents, 2)} mm")
    print(f"OK {asm_path} | assembled extents={np.round(assembled_tm.extents, 2)} mm")
    print(f"OK {png_path}")


if __name__ == "__main__":
    main()
