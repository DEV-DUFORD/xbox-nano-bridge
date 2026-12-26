// Parametric 3D-Printable Ultra-Slim Snap-Fit Enclosure (Screenless / Zero-Solder)
// Hardware: Bare nice!nano v2.0 (no nice!view screen required)
// Dimensions: 41.0 x 24.6 x 10.6 mm
// Print settings: 0.4 mm nozzle, 0.2 mm layer height, PLA/PETG, ZERO supports!

$fn = 48;

// Select what to render: "assembled", "exploded", "bottom", "top_print", "both_print"
RENDER_MODE = "both_print";

WALL            = 2.0;
FLOOR_H         = 1.4;
ROOF_H          = 1.6;
CHAMFER         = 1.1;
CORNER_R        = 3.6;

NANO_L          = 33.45;
NANO_W          = 18.25;
NANO_STANDOFF_H = 1.3;
NANO_PCB_H      = 1.6;

INNER_L         = 37.0;
INNER_W         = 20.6;
OUTER_L         = INNER_L + 2 * WALL; // 41.0 mm
OUTER_W         = INNER_W + 2 * WALL; // 24.6 mm

Z_NANO_BOT      = FLOOR_H + NANO_STANDOFF_H; // 2.7
Z_NANO_TOP      = Z_NANO_BOT + NANO_PCB_H;   // 4.3
Z_LID_INNER     = 9.0;
TOTAL_H         = Z_LID_INNER + ROOF_H;      // 10.6 mm
SEAM_Z          = 7.8;

CLEARANCE       = 0.25;
SNAP_X          = [-9.0, 9.0];
SNAP_W          = 6.0;
SNAP_T          = 1.15;
SNAP_BUMP       = 0.50;
SNAP_Z_CENTER   = 5.95;
SNAP_BOTTOM_Z   = 5.05;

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
        translate([0, 0, z1]) linear_extrude(z2 - z1) rrect(lx, ly, r);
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

module slim_bottom_tray() {
    nano_x0 = -INNER_L/2;
    nano_x1 = nano_x0 + NANO_L;
    nano_y0 = -NANO_W/2;
    nano_y1 = NANO_W/2;
    rail_h  = Z_NANO_TOP + 0.35;

    difference() {
        union() {
            difference() {
                chamfered_rbox(OUTER_L, OUTER_W, SEAM_Z, CORNER_R, ch_bot = CHAMFER, ch_top = 0);
                translate([0, 0, FLOOR_H])
                    linear_extrude(SEAM_Z - FLOOR_H + 1)
                        rrect(INNER_L, INNER_W, max(1.2, CORNER_R - WALL));
            }
            box_at(nano_x0, nano_x1 + 1.8, -INNER_W/2 - 0.2, nano_y0, FLOOR_H - 0.2, rail_h);
            box_at(nano_x0, nano_x1 + 1.8, nano_y1, INNER_W/2 + 0.2, FLOOR_H - 0.2, rail_h);
            box_at(nano_x1, nano_x1 + 1.8, -NANO_W/2, NANO_W/2, FLOOR_H - 0.2, rail_h);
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

        // 4 tight flush-locking snap detents
        det_w = SNAP_W + 0.5;
        det_d = SNAP_BUMP + 0.10;
        dzt   = SNAP_Z_CENTER + 0.45;
        dzb   = SNAP_Z_CENTER - 0.55;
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
                                [yw, dzt + 0.30],
                                [yi, dzt + 0.30]
                            ]);
            }

        // Back seam fingernail pry notch
        box_at(OUTER_L/2 - 0.9, OUTER_L/2 + 1.0, -3.0, 3.0, SEAM_Z - 1.0, SEAM_Z + 0.5);
    }
}

module slim_top_lid() {
    lid_h = TOTAL_H - SEAM_Z;
    led_x = -INNER_L/2 + 6.5;

    union() {
        difference() {
            translate([0, 0, SEAM_Z])
                chamfered_rbox(OUTER_L, OUTER_W, lid_h, CORNER_R, ch_bot = 0, ch_top = CHAMFER);
            translate([0, 0, SEAM_Z - 1])
                linear_extrude(Z_LID_INNER - SEAM_Z + 1)
                    rrect(INNER_L, INNER_W, max(1.2, CORNER_R - WALL));
            // Top blue-LED viewport with 45-deg chamfer
            translate([led_x, 0, Z_LID_INNER - 0.5]) cylinder(h = ROOF_H + 1.0, r = 1.15);
            translate([led_x, 0, TOTAL_H - 0.75]) cylinder(h = 0.8, r1 = 1.15, r2 = 1.85);
        }

        // 4 integral PCB hold-down clamping posts (prevents PCB lift on USB-C unplug)
        for (cx = [[-12.0, -8.0], [9.5, 13.5]]) {
            box_at(cx[0], cx[1], -8.5, -6.8, Z_NANO_TOP + 0.20, Z_LID_INNER + 0.2);
            box_at(cx[0], cx[1],  6.8,  8.5, Z_NANO_TOP + 0.20, Z_LID_INNER + 0.2);
        }

        // 4 compliant snap-fit cantilever arms
        for (sx = SNAP_X)
            for (side = [-1, 1]) {
                yo = side * (INNER_W/2 - CLEARANCE);
                yi = side * (INNER_W/2 - CLEARANCE - SNAP_T);
                yt = side * (INNER_W/2 - CLEARANCE + SNAP_BUMP);
                box_at(sx - SNAP_W/2, sx + SNAP_W/2, min(yi, yo), max(yi, yo), SNAP_BOTTOM_Z, Z_LID_INNER + 0.2);
                translate([sx, 0, 0])
                    rotate([90, 0, 90])
                        linear_extrude(SNAP_W, center = true)
                            polygon([
                                [yo - side*0.2, SNAP_Z_CENTER - 0.40 - SNAP_BUMP],
                                [yo,            SNAP_Z_CENTER - 0.40 - SNAP_BUMP],
                                [yt,            SNAP_Z_CENTER - 0.40],
                                [yt,            SNAP_Z_CENTER + 0.40],
                                [yo,            SNAP_Z_CENTER + 0.40 + SNAP_BUMP],
                                [yo - side*0.2, SNAP_Z_CENTER + 0.40 + SNAP_BUMP]
                            ]);
            }

        // Front & back alignment lip tabs
        xf = -INNER_L/2 + CLEARANCE;
        xb =  INNER_L/2 - CLEARANCE;
        box_at(xf, xf + 1.0, -7.8, -5.2, SEAM_Z - 1.5, Z_LID_INNER + 0.2);
        box_at(xf, xf + 1.0,  5.2,  7.8, SEAM_Z - 1.5, Z_LID_INNER + 0.2);
        box_at(xb - 1.0, xb, -4.0,  4.0, SEAM_Z - 1.5, Z_LID_INNER + 0.2);
    }
}

if (RENDER_MODE == "assembled") {
    slim_bottom_tray();
    slim_top_lid();
} else if (RENDER_MODE == "exploded") {
    slim_bottom_tray();
    translate([0, 0, 10]) slim_top_lid();
} else if (RENDER_MODE == "bottom") {
    slim_bottom_tray();
} else if (RENDER_MODE == "top_print") {
    translate([0, 0, TOTAL_H]) rotate([180, 0, 0]) slim_top_lid();
} else {
    translate([0, -16, 0]) slim_bottom_tray();
    translate([0,  16, TOTAL_H]) rotate([180, 0, 0]) slim_top_lid();
}
