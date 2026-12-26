// Parametric 3D-Printable Snap-Fit Enclosure for Xbox Nano BLE->XInput Bridge
// Hardware: nice!nano v2.0 + nice!view (stacked with flexible wires)
// Print settings: 0.4 mm nozzle, 0.2 mm layer height, PLA/PETG, ZERO supports!
//   - Bottom tray prints upright (bottom on build plate)
//   - Top lid prints upside-down (front bezel face on build plate)

$fn = 48;

// Select what to render: "assembled", "exploded", "bottom", "top_print", "both_print"
RENDER_MODE = "both_print";

// ---------------- Parametric Dimensions (mm) ----------------
WALL            = 2.0;
FLOOR_H         = 1.6;
ROOF_H          = 1.6;
CHAMFER         = 1.2;
CORNER_R        = 3.6;

NANO_L          = 33.45;  // 33.02 mm + smooth 0.43 mm clearance
NANO_W          = 18.25;  // 17.78 mm + smooth 0.47 mm clearance
NANO_STANDOFF_H = 1.3;    // Clears downward-facing SMD components (~1.0-1.2 mm)
NANO_PCB_H      = 1.6;

WIRE_GAP        = 8.2;    // Keeps SEAM_Z = 13.1 mm identical for existing top lid!

VIEW_L          = 36.8;   // 36.0 mm + V-cut/flex clearance
VIEW_W          = 14.7;   // 14.0 mm + effortless V-cut drop-in clearance
VIEW_TOTAL_H    = 2.9;
HEADER_AT_USBC  = true;   // Set false if 5-pin header is on the back side

WIN_L           = 26.6;   // Active area ~25.6 mm (calibrated for symmetric L/R bezel)
WIN_W           = 11.4;   // Active area ~10.8 mm
WIN_X_OFFSET    = HEADER_AT_USBC ? 0.15 : -0.15;

INNER_L         = 38.6;
INNER_W         = 20.6;
OUTER_L         = INNER_L + 2 * WALL; // 42.6 mm
OUTER_W         = INNER_W + 2 * WALL; // 24.6 mm

Z_NANO_BOT      = FLOOR_H + NANO_STANDOFF_H; // 2.4
Z_NANO_TOP      = Z_NANO_BOT + NANO_PCB_H;   // 4.0
Z_VIEW_BOT      = Z_NANO_TOP + WIRE_GAP;     // 12.7
Z_VIEW_TOP      = Z_VIEW_BOT + VIEW_TOTAL_H; // 15.6
TOTAL_H         = Z_VIEW_TOP + ROOF_H;       // 17.2
SEAM_Z          = Z_VIEW_BOT + 0.4;          // 13.1 (keeps top lid identical!)

CLEARANCE       = 0.25;
SNAP_X          = [-10.0, 10.0];
SNAP_W          = 6.0;
SNAP_T          = 1.15;
SNAP_BUMP       = 0.55;
SNAP_Z_CENTER   = SEAM_Z - 3.2;              // 9.9 (mates with existing top lid)
SNAP_BOTTOM_Z   = SEAM_Z - 4.4;              // 8.7

INCLUDE_KEYCHAIN = false;
LOOP_EXT         = 7.2;
LOOP_W           = 11.0;
LOOP_HOLE_D      = 4.6;
LOOP_H           = 5.2;

// ---------------- Helpers ----------------
module rrect(w, h, r) {
    offset(r = r) offset(delta = -r) square([w, h], center = true);
}

module chamfered_rbox(lx, ly, lz, r, ch_bot = 0, ch_top = 0) {
    z1 = ch_bot;
    z2 = lz - ch_top;
    union() {
        if (ch_bot > 0)
            hull() {
                linear_extrude(0.02) rrect(lx - 2*ch_bot, ly - 2*ch_bot, max(0.6, r - ch_bot));
                translate([0, 0, z1 - 0.02]) linear_extrude(0.02) rrect(lx, ly, r);
            }
        translate([0, 0, z1])
            linear_extrude(z2 - z1) rrect(lx, ly, r);
        if (ch_top > 0)
            hull() {
                translate([0, 0, z2]) linear_extrude(0.02) rrect(lx, ly, r);
                translate([0, 0, lz - 0.02]) linear_extrude(0.02) rrect(lx - 2*ch_top, ly - 2*ch_top, max(0.6, r - ch_top));
            }
    }
}

module box_at(x0, x1, y0, y1, z0, z1) {
    translate([x0, y0, z0]) cube([x1 - x0, y1 - y0, z1 - z0]);
}

module keychain_loop() {
    cx = OUTER_L/2 + LOOP_EXT - LOOP_W/2;
    difference() {
        union() {
            translate([cx, 0, 0]) cylinder(h = LOOP_H, r = LOOP_W/2);
            box_at(OUTER_L/2 - 2.0, cx, -LOOP_W/2, LOOP_W/2, 0, LOOP_H);
        }
        translate([cx, 0, -1]) cylinder(h = LOOP_H + 2, d = LOOP_HOLE_D);
        translate([cx, 0, -0.05]) cylinder(h = 0.8, r1 = LOOP_HOLE_D/2 + 0.7, r2 = LOOP_HOLE_D/2);
        translate([cx, 0, LOOP_H - 0.75]) cylinder(h = 0.8, r1 = LOOP_HOLE_D/2, r2 = LOOP_HOLE_D/2 + 0.7);
    }
}

// ---------------- Bottom Tray ----------------
module bottom_tray() {
    nano_x0 = -INNER_L/2;
    nano_x1 = nano_x0 + NANO_L;
    nano_y0 = -NANO_W/2;
    nano_y1 = NANO_W/2;
    rail_h  = Z_NANO_TOP + 0.6;

    union() {
        difference() {
            union() {
                difference() {
                    chamfered_rbox(OUTER_L, OUTER_W, SEAM_Z, CORNER_R, ch_bot = CHAMFER, ch_top = 0);
                    translate([0, 0, FLOOR_H])
                        linear_extrude(SEAM_Z - FLOOR_H + 1)
                            rrect(INNER_L, INNER_W, max(1.2, CORNER_R - WALL));
                }
                // Straight drop-in nice!nano cradle rails + solid rear back-stop wall + standoffs
                box_at(nano_x0, nano_x1 + 1.8, -INNER_W/2 - 0.2, nano_y0, FLOOR_H - 0.2, rail_h);
                box_at(nano_x0, nano_x1 + 1.8, nano_y1, INNER_W/2 + 0.2, FLOOR_H - 0.2, rail_h);
                box_at(nano_x1, nano_x1 + 1.8, -NANO_W/2, -3.0, FLOOR_H - 0.2, rail_h);
                box_at(nano_x1, nano_x1 + 1.8, 3.0, NANO_W/2, FLOOR_H - 0.2, rail_h);
                box_at(nano_x1, nano_x1 + 1.8, -3.0, 3.0, FLOOR_H - 0.2, Z_NANO_TOP);
                for (lx0 = [nano_x0 + 1.0, nano_x1 - 5.2]) {
                    box_at(lx0, lx0 + 4.2, nano_y0 - 0.2, nano_y0 + 1.5, FLOOR_H - 0.2, Z_NANO_BOT);
                    box_at(lx0, lx0 + 4.2, nano_y1 - 1.5, nano_y1 + 0.2, FLOOR_H - 0.2, Z_NANO_BOT);
                }
            }

            // Crisp tailored USB-C cutout on front (-X) wall (10.0 x 4.2 mm, R=1.6 mm)
            translate([-OUTER_L/2 - 1.5, 0, Z_NANO_BOT + NANO_PCB_H/2])
                rotate([0, 90, 0])
                    linear_extrude(WALL + 3.0)
                        rrect(4.2, 10.0, 1.6);

            // 4 tight, flush-locking snap-fit detent grooves (mates with existing top lid)
            det_w = SNAP_W + 0.5;
            det_d = SNAP_BUMP + 0.10;
            dzt   = SNAP_Z_CENTER + 0.60;
            dzb   = SNAP_Z_CENTER - 0.70;
            for (sx = SNAP_X)
                for (side = [-1, 1]) {
                    yw = side * (INNER_W/2);
                    yd = side * (INNER_W/2 + det_d);
                    yi = side * (INNER_W/2 - 0.5);
                    translate([sx, 0, 0])
                        rotate([90, 0, 90])
                            linear_extrude(det_w, center = true)
                                polygon([
                                    [yi, dzb - det_d],
                                    [yw, dzb - det_d],
                                    [yd, dzb],
                                    [yd, dzt],
                                    [yw, dzt + 0.35],
                                    [yi, dzt + 0.35]
                                ]);
                }

            // Subtle blue LED viewport pinhole
            translate([-13.5, OUTER_W/2 + 1.0, 4.6])
                rotate([90, 0, 0]) cylinder(h = WALL + 2.0, r = 0.9);

            // Fingernail pry notch on back seam
            box_at(OUTER_L/2 - 0.9, OUTER_L/2 + 1.0, -3.0, 3.0, SEAM_Z - 1.1, SEAM_Z + 0.5);
        }

        if (INCLUDE_KEYCHAIN) keychain_loop();
    }
}

// ---------------- Top Lid ----------------
module top_lid() {
    lid_h = TOTAL_H - SEAM_Z;
    vx0 = -VIEW_L/2; vx1 = VIEW_L/2;
    vy0 = -VIEW_W/2; vy1 = VIEW_W/2;
    cz0 = Z_VIEW_TOP - 2.2; cz1 = Z_VIEW_TOP + 0.2;
    ct  = 1.15;

    union() {
        difference() {
            translate([0, 0, SEAM_Z])
                chamfered_rbox(OUTER_L, OUTER_W, lid_h, CORNER_R, ch_bot = 0, ch_top = CHAMFER);

            translate([0, 0, SEAM_Z - 1])
                linear_extrude(Z_VIEW_TOP - SEAM_Z + 1)
                    rrect(INNER_L, INNER_W, max(1.2, CORNER_R - WALL));

            // 45-degree chamfered display bezel window
            translate([WIN_X_OFFSET, 0, 0]) {
                hull() {
                    translate([0, 0, Z_VIEW_TOP - 0.5]) linear_extrude(0.05) rrect(WIN_L, WIN_W, 0.8);
                    translate([0, 0, Z_VIEW_TOP + 0.35]) linear_extrude(0.05) rrect(WIN_L, WIN_W, 0.8);
                }
                hull() {
                    translate([0, 0, Z_VIEW_TOP + 0.35]) linear_extrude(0.05) rrect(WIN_L, WIN_W, 0.8);
                    translate([0, 0, TOTAL_H + 0.1]) linear_extrude(0.05) rrect(WIN_L + 2.2, WIN_W + 2.2, 1.4);
                }
            }
        }

        // nice!view drop-in retention cradle
        box_at(vx0 - ct, vx1 + ct, vy0 - ct, vy0, cz0, cz1);
        box_at(vx0 - ct, vx1 + ct, vy1, vy1 + ct, cz0, cz1);
        box_at(vx0 - ct, vx0, vy0 - ct, vy0 + 2.4, cz0, cz1);
        box_at(vx0 - ct, vx0, vy1 - 2.4, vy1 + ct, cz0, cz1);
        box_at(vx1, vx1 + ct, vy0 - ct, vy0 + 2.4, cz0, cz1);
        box_at(vx1, vx1 + ct, vy1 - 2.4, vy1 + ct, cz0, cz1);
        // 4 integral PCB hold-down clamping legs (prevents nice!nano pivoting on USB-C unplug)
        for (cx = [[1.0, 5.0], [9.5, 13.0]]) {
            box_at(cx[0], cx[1], vy0 - ct, vy0, Z_NANO_TOP + 0.20, cz0 + 0.4);
            box_at(cx[0], cx[1], vy1, vy1 + ct, Z_NANO_TOP + 0.20, cz0 + 0.4);
        }

        // 4 compliant snap-fit cantilever arms
        for (sx = SNAP_X)
            for (side = [-1, 1]) {
                yo = side * (INNER_W/2 - CLEARANCE);
                yi = side * (INNER_W/2 - CLEARANCE - SNAP_T);
                yt = side * (INNER_W/2 - CLEARANCE + SNAP_BUMP);
                box_at(sx - SNAP_W/2, sx + SNAP_W/2, min(yi, yo), max(yi, yo), SNAP_BOTTOM_Z, Z_VIEW_TOP + 0.2);
                translate([sx, 0, 0])
                    rotate([90, 0, 90])
                        linear_extrude(SNAP_W, center = true)
                            polygon([
                                [yo - side*0.2, SNAP_Z_CENTER - 0.55 - SNAP_BUMP],
                                [yo,            SNAP_Z_CENTER - 0.55 - SNAP_BUMP],
                                [yt,            SNAP_Z_CENTER - 0.55],
                                [yt,            SNAP_Z_CENTER + 0.55],
                                [yo,            SNAP_Z_CENTER + 0.55 + SNAP_BUMP],
                                [yo - side*0.2, SNAP_Z_CENTER + 0.55 + SNAP_BUMP]
                            ]);
            }

        // Front & back alignment lip tabs
        xf = -INNER_L/2 + CLEARANCE;
        xb =  INNER_L/2 - CLEARANCE;
        box_at(xf, xf + 1.0, -7.5, -4.5, SEAM_Z - 1.8, Z_VIEW_TOP + 0.2);
        box_at(xf, xf + 1.0,  4.5,  7.5, SEAM_Z - 1.8, Z_VIEW_TOP + 0.2);
        box_at(xb - 1.0, xb, -4.0,  4.0, SEAM_Z - 1.8, Z_VIEW_TOP + 0.2);
    }
}

// ---------------- Render Dispatch ----------------
if (RENDER_MODE == "assembled") {
    bottom_tray();
    top_lid();
} else if (RENDER_MODE == "exploded") {
    bottom_tray();
    translate([0, 0, 12]) top_lid();
} else if (RENDER_MODE == "bottom") {
    bottom_tray();
} else if (RENDER_MODE == "top_print") {
    translate([0, 0, TOTAL_H]) rotate([180, 0, 0]) top_lid();
} else {
    // Both parts laid flat, ready to print without supports
    translate([0, -16, 0]) bottom_tray();
    translate([0,  16, TOTAL_H]) rotate([180, 0, 0]) top_lid();
}
