//
// stitcher.zig
//
// Bidirectional scrolling long-screenshot stitcher combining fast 8-strip SIMD
// row hashing with a noise-tolerant trimmed-SAD fallback and automatic sticky
// header/footer deduplication.
//

const std = @import("std");
const pixel = @import("pixel.zig");

pub const STRIP_COUNT = 8;
pub const SIG_COLS = 64;
pub const MAX_CANVAS_ROWS = 32000;
pub const MAX_CANVAS_PIXELS = 40_000_000;

const HashSlot = struct {
    key: u32 = 0,
    count: i32 = 0,
    rows: [3]i32 = .{ 0, 0, 0 },
};

// Incremental row-matching stitcher for scrolling captures.
pub const Stitcher = struct {
    allocator: std.mem.Allocator,
    width: usize,
    height: usize,
    max_rows: usize,
    strip_start_x: usize,
    strip_width: usize,
    canvas: []u32,
    canvas_hashes: []u32,
    canvas_sigs: []u8,
    frame_hashes: []u32,
    prev_hashes: []u32,
    frame_sigs: []u8,
    prev_sigs: []u8,
    frame_vars: []u16,
    table: []HashSlot,
    votes: []i32,
    origin_row: i32,
    top_row: i32 = 0,
    bottom_row: i32 = 0,
    body_top: i32 = 0,
    body_bottom: i32 = 0,
    sticky_top: i32 = 0,
    sticky_bottom: i32 = 0,
    last_pos: i32 = 0,
    started: bool = false,
    lost: bool = false,
    full: bool = false,

    // Allocate stitcher buffers for frames of (width x height) pixels.
    pub fn init(allocator: std.mem.Allocator, width: usize, height: usize) !Stitcher {
        if (width < 16 or height < 16) return error.FrameTooSmall;

        const cap_rows = @min(MAX_CANVAS_ROWS, MAX_CANVAS_PIXELS / width);
        if (height > cap_rows) return error.FrameTooLarge;

        const strip_x0 = width / 16;
        const strip_w = @max((width - 2 * strip_x0) / STRIP_COUNT, 1);

        var table_size: usize = 1024;
        while (table_size < height * STRIP_COUNT * 6) table_size *= 2;

        const canvas = try allocator.alloc(u32, height * width);
        errdefer allocator.free(canvas);
        const canvas_hashes = try allocator.alloc(u32, height * STRIP_COUNT);
        errdefer allocator.free(canvas_hashes);
        const canvas_sigs = try allocator.alloc(u8, height * SIG_COLS);
        errdefer allocator.free(canvas_sigs);
        const frame_hashes = try allocator.alloc(u32, height * STRIP_COUNT);
        errdefer allocator.free(frame_hashes);
        const prev_hashes = try allocator.alloc(u32, height * STRIP_COUNT);
        errdefer allocator.free(prev_hashes);
        const frame_sigs = try allocator.alloc(u8, height * SIG_COLS);
        errdefer allocator.free(frame_sigs);
        const prev_sigs = try allocator.alloc(u8, height * SIG_COLS);
        errdefer allocator.free(prev_sigs);
        const frame_vars = try allocator.alloc(u16, height);
        errdefer allocator.free(frame_vars);
        const table = try allocator.alloc(HashSlot, table_size);
        errdefer allocator.free(table);
        const votes = try allocator.alloc(i32, height * 2 + 1);
        errdefer allocator.free(votes);

        @memset(prev_hashes, 0);
        @memset(prev_sigs, 0);

        return .{
            .allocator = allocator,
            .width = width,
            .height = height,
            .max_rows = cap_rows,
            .strip_start_x = strip_x0,
            .strip_width = strip_w,
            .canvas = canvas,
            .canvas_hashes = canvas_hashes,
            .canvas_sigs = canvas_sigs,
            .frame_hashes = frame_hashes,
            .prev_hashes = prev_hashes,
            .frame_sigs = frame_sigs,
            .prev_sigs = prev_sigs,
            .frame_vars = frame_vars,
            .table = table,
            .votes = votes,
            .origin_row = 0,
        };
    }

    // Release all stitcher buffers.
    pub fn deinit(self: *Stitcher) void {
        self.allocator.free(self.canvas);
        self.allocator.free(self.canvas_hashes);
        self.allocator.free(self.canvas_sigs);
        self.allocator.free(self.frame_hashes);
        self.allocator.free(self.prev_hashes);
        self.allocator.free(self.frame_sigs);
        self.allocator.free(self.prev_sigs);
        self.allocator.free(self.frame_vars);
        self.allocator.free(self.table);
        self.allocator.free(self.votes);
    }

    // Return total stitched height in rows so far.
    pub fn total_rows(self: *const Stitcher) usize {
        if (!self.started) return 0;
        return @intCast(self.bottom_row - self.top_row);
    }

    // Return a slice pointing to the stitched canvas rows [top_row..bottom_row).
    pub fn result_pixels(self: *const Stitcher) []const u32 {
        if (!self.started) return &.{};
        const start_row: usize = @intCast(self.origin_row + self.top_row);
        const rows = self.total_rows();
        return self.canvas[start_row * self.width .. (start_row + rows) * self.width];
    }

    inline fn luma(px: u32) u8 {
        const b = px & 0xFF;
        const g = (px >> 8) & 0xFF;
        const r = (px >> 16) & 0xFF;
        return @intCast((r * 77 + g * 150 + b * 29) >> 8);
    }

    fn sig_trimmed_var(sig: []const u8) u32 {
        var qv: [4]u32 = .{ 0, 0, 0, 0 };
        inline for (0..4) |qi| {
            const base = qi * 16;
            var e: u32 = 0;
            for (1..16) |k| {
                const diff: i32 = @as(i32, sig[base + k]) - @as(i32, sig[base + k - 1]);
                e += @intCast(if (diff < 0) -diff else diff);
            }
            qv[qi] = e;
        }
        const max_qv = @max(@max(qv[0], qv[1]), @max(qv[2], qv[3]));
        return qv[0] + qv[1] + qv[2] + qv[3] - max_qv;
    }

    // Hash all strips and extract compact 64-column luma signatures & row detail energy.
    fn analyze_frame(self: *Stitcher, frame: [*]const u32, stride_pixels: usize) void {
        const x0 = self.strip_start_x;
        const inner_w = @max(self.width - 2 * x0, 1);
        for (0..self.height) |y| {
            const row = frame + y * stride_pixels;
            const strip_row = row + x0;
            const out_h = self.frame_hashes[y * STRIP_COUNT ..];
            for (0..STRIP_COUNT) |s| {
                out_h[s] = pixel.row_hash_strip(strip_row + s * self.strip_width, self.strip_width);
            }
            const sig = self.frame_sigs[y * SIG_COLS ..][0..SIG_COLS];
            for (0..SIG_COLS) |c| {
                const sx = x0 + (c * inner_w) / SIG_COLS;
                sig[c] = luma(row[sx]);
            }
            self.frame_vars[y] = @intCast(@min(sig_trimmed_var(sig), 65535));
        }
    }

    // Trimmed 4-quarter SAD over 64-byte row signatures: drops the single worst
    // 16-sample quarter so localized animations, cursors, or scrollbars do not
    // corrupt row matching. Returns sum over 48 samples (max 48 * 255 = 12240).
    fn row_trimmed_sad(a: []const u8, b: []const u8) u32 {
        var q: [4]u32 = .{ 0, 0, 0, 0 };
        inline for (0..4) |qi| {
            const base = qi * 16;
            var sum: u32 = 0;
            inline for (0..16) |k| {
                const av: i32 = a[base + k];
                const bv: i32 = b[base + k];
                const d = av - bv;
                sum += @intCast(if (d < 0) -d else d);
            }
            q[qi] = sum;
        }
        const worst = @max(@max(q[0], q[1]), @max(q[2], q[3]));
        return q[0] + q[1] + q[2] + q[3] - worst;
    }

    // Full 64-sample average abs difference (0..255).
    fn row_full_sad(a: []const u8, b: []const u8) u32 {
        var sum: u32 = 0;
        for (0..SIG_COLS) |k| {
            const av: i32 = a[k];
            const bv: i32 = b[k];
            const d = av - bv;
            sum += @intCast(if (d < 0) -d else d);
        }
        return sum;
    }

    // Write one frame row into canvas row r and record its strip hashes and signature.
    fn store_row(self: *Stitcher, canvas_r: i32, frame_row: [*]const u32, hashes: []const u32, sig: []const u8) void {
        const phys: usize = @intCast(self.origin_row + canvas_r);
        const dst = self.canvas[phys * self.width .. (phys + 1) * self.width];
        @memcpy(dst, frame_row[0..self.width]);
        const hdst = self.canvas_hashes[phys * STRIP_COUNT .. (phys + 1) * STRIP_COUNT];
        @memcpy(hdst, hashes[0..STRIP_COUNT]);
        const sdst = self.canvas_sigs[phys * SIG_COLS .. (phys + 1) * SIG_COLS];
        @memcpy(sdst, sig[0..SIG_COLS]);
    }

    // Start with one frame. Grow toward the scrolling direction, leaving the
    // existing result intact if the allocator cannot extend any buffer.
    fn reserve_rows(self: *Stitcher, top: i32, bottom: i32) !void {
        const rows: usize = @intCast(bottom - top);
        if (rows > self.max_rows) return error.CanvasFull;
        const capacity = self.canvas.len / self.width;
        if (self.origin_row + top >= 0 and self.origin_row + bottom <= capacity) return;
        const room = @min(self.max_rows, @max(rows, capacity + capacity / 2));
        if (room > capacity) {
            const new_hashes = try self.allocator.realloc(self.canvas_hashes, room * STRIP_COUNT);
            self.canvas_hashes = new_hashes;
            const new_sigs = try self.allocator.realloc(self.canvas_sigs, room * SIG_COLS);
            self.canvas_sigs = new_sigs;
            const new_canvas = try self.allocator.realloc(self.canvas, room * self.width);
            self.canvas = new_canvas;
        }
        const extra: i32 = @intCast(room - rows);
        const origin = -top + if (top < self.top_row) extra else 0;
        if (origin == self.origin_row) return;
        const start: usize = @intCast(self.origin_row + self.top_row);
        const dest: usize = @intCast(origin + self.top_row);
        const len = self.total_rows();
        @memmove(self.canvas[dest * self.width ..][0 .. len * self.width], self.canvas[start * self.width ..][0 .. len * self.width]);
        @memmove(self.canvas_hashes[dest * STRIP_COUNT ..][0 .. len * STRIP_COUNT], self.canvas_hashes[start * STRIP_COUNT ..][0 .. len * STRIP_COUNT]);
        @memmove(self.canvas_sigs[dest * SIG_COLS ..][0 .. len * SIG_COLS], self.canvas_sigs[start * SIG_COLS ..][0 .. len * SIG_COLS]);
        self.origin_row = origin;
    }

    // Compute the mean of the best (lowest-error) 65% of row errors.
    // Dropping the worst 35% prevents a sticky header/footer from poisoning
    // an otherwise exact match on the first scroll step before margins are known.
    fn trimmed_row_mean(errs: []u32) u32 {
        if (errs.len == 0) return 100000;
        // Insertion sort (errs.len <= 48).
        for (1..errs.len) |i| {
            const v = errs[i];
            var j = i;
            while (j > 0 and errs[j - 1] > v) : (j -= 1) errs[j] = errs[j - 1];
            errs[j] = v;
        }
        const keep = @max(@as(usize, 1), (errs.len * 65) / 100);
        var sum: u64 = 0;
        for (0..keep) |i| sum += errs[i];
        return @intCast(sum / keep);
    }

    // Dense 48-row trimmed-SAD verification over the entire overlap region.
    // Returns mean per-sample trimmed error * 16 (0..4080), or 100000 if overlap is too small.
    fn verify_delta_dense16(self: *const Stitcher, delta: i32) u32 {
        const h_i32: i32 = @intCast(self.height);
        const new_pos = self.last_pos + delta;
        const margin_top = self.sticky_top;
        const margin_bot = self.sticky_bottom;
        const y_lo: i32 = @max(margin_top, self.body_top - new_pos);
        const y_hi: i32 = @min(h_i32 - margin_bot, self.body_bottom - new_pos);
        const min_overlap = @max(@as(i32, 16), @divTrunc(h_i32, 6));
        if (y_hi - y_lo < min_overlap) return 100000;

        const stride = @max(@as(i32, 1), @divTrunc(y_hi - y_lo, 96));
        var row_errs: [64]u32 = undefined;
        var count: usize = 0;
        var y = y_lo;
        while (y < y_hi and count < row_errs.len) : (y += stride) {
            const yu: usize = @intCast(y);
            const cur_s = self.frame_sigs[yu * SIG_COLS ..][0..SIG_COLS];
            const prev_s = self.prev_sigs[yu * SIG_COLS ..][0..SIG_COLS];
            // Skip rows completely identical to previous frame at same Y (sticky bars).
            if (row_full_sad(cur_s, prev_s) <= 2 * SIG_COLS) continue;
            const cr = new_pos + y;
            if (cr < self.top_row or cr >= self.bottom_row) continue;
            const phys: usize = @intCast(self.origin_row + cr);
            const can_s = self.canvas_sigs[phys * SIG_COLS ..][0..SIG_COLS];
            // Skip blank-vs-blank rows so empty line spacing never gives false zero error.
            if (self.frame_vars[yu] < 120 and sig_trimmed_var(can_s) < 120) continue;
            row_errs[count] = (row_trimmed_sad(cur_s, can_s) * 16) / 48;
            count += 1;
        }
        if (count < 6) return 100000;
        return trimmed_row_mean(row_errs[0..count]);
    }

    // Verify a candidate delta against the stored canvas using trimmed row SAD.
    // Returns mean per-sample trimmed error (0..255) over the best 65% of overlap rows.
    fn verify_delta_against_canvas(self: *const Stitcher, delta: i32) u32 {
        const e16 = self.verify_delta_dense16(delta);
        if (e16 >= 100000) return 255;
        return @min(255, e16 / 16);
    }

    // Stage 0: Fast exact 8-strip SIMD hash voting.
    fn match_exact_hash(self: *Stitcher) ?i32 {
        @memset(self.table, .{});
        const h_i32: i32 = @intCast(self.height);
        const search_lo = @max(self.body_top, self.last_pos - h_i32);
        const search_hi = @min(self.body_bottom, self.last_pos + 2 * h_i32);
        if (search_hi <= search_lo) return null;
        const mask = self.table.len - 1;

        var cr: i32 = search_lo;
        while (cr < search_hi) : (cr += 1) {
            const phys: usize = @intCast(self.origin_row + cr);
            const row_h = self.canvas_hashes[phys * STRIP_COUNT ..];
            for (0..STRIP_COUNT) |s| {
                const key = row_h[s];
                var slot_idx = (@as(usize, key) ^ (s * 0x9E3779B9)) & mask;
                while (true) {
                    const slot = &self.table[slot_idx];
                    if (slot.count == 0) {
                        slot.key = key;
                        slot.count = 1;
                        slot.rows[0] = cr;
                        break;
                    }
                    if (slot.key == key) {
                        if (slot.count < 3) {
                            slot.rows[@intCast(slot.count)] = cr;
                        }
                        slot.count += 1;
                        break;
                    }
                    slot_idx = (slot_idx + 1) & mask;
                }
            }
        }

        @memset(self.votes, 0);
        for (0..self.height) |y| {
            const fy_hashes = self.frame_hashes[y * STRIP_COUNT ..];
            const py_hashes = self.prev_hashes[y * STRIP_COUNT ..];
            for (0..STRIP_COUNT) |s| {
                const key = fy_hashes[s];
                if (key == py_hashes[s]) continue; // Ignore static headers/sidebars.
                var slot_idx = (@as(usize, key) ^ (s * 0x9E3779B9)) & mask;
                while (true) {
                    const slot = &self.table[slot_idx];
                    if (slot.count == 0) break;
                    if (slot.key == key) {
                        if (slot.count <= 3) {
                            var k: usize = 0;
                            while (k < @as(usize, @intCast(slot.count))) : (k += 1) {
                                const delta = (slot.rows[k] - @as(i32, @intCast(y))) - self.last_pos;
                                if (delta >= -h_i32 and delta <= h_i32) {
                                    self.votes[@intCast(delta + h_i32)] += 1;
                                }
                            }
                        }
                        break;
                    }
                    slot_idx = (slot_idx + 1) & mask;
                }
            }
        }

        var best_votes: i32 = 0;
        var second_votes: i32 = 0;
        var best_delta: i32 = 0;
        for (self.votes, 0..) |v, idx| {
            if (v > best_votes) {
                second_votes = best_votes;
                best_votes = v;
                best_delta = @as(i32, @intCast(idx)) - h_i32;
            } else if (v > second_votes) {
                second_votes = v;
            }
        }

        if (best_votes >= 6 and best_votes >= second_votes * 2 and best_delta != 0) {
            if (self.verify_delta_against_canvas(best_delta) <= 14) {
                return best_delta;
            }
        }
        return null;
    }

    // Stage 1: Noise-tolerant coarse-to-fine trimmed-SAD matcher.
    // Resilient to smooth-scrolling subpixel differences, translucent headers,
    // blinking carets, and localized animations.
    fn match_robust_sad(self: *const Stitcher) ?i32 {
        const h_i32: i32 = @intCast(self.height);
        const max_anchors = 36;
        var anchors: [max_anchors]i32 = undefined;
        var anchor_count: usize = 0;

        // Pick evenly distributed, non-static, high-detail rows across the frame.
        const bands = max_anchors;
        const min_var_pass = [_]u16{ 120, 28 };
        for (min_var_pass) |min_var| {
            anchor_count = 0;
            for (0..bands) |b| {
                const y0 = (b * self.height) / bands;
                const y1 = ((b + 1) * self.height) / bands;
                if (y1 <= y0) continue;
                var best_y: ?usize = null;
                var best_score: u32 = 0;
                for (y0..y1) |y| {
                    const v = self.frame_vars[y];
                    if (v < min_var) continue;
                    const cur_s = self.frame_sigs[y * SIG_COLS ..][0..SIG_COLS];
                    const prev_s = self.prev_sigs[y * SIG_COLS ..][0..SIG_COLS];
                    const sdiff = row_full_sad(cur_s, prev_s);
                    if (sdiff <= 2 * SIG_COLS) continue; // Static header/footer/blank row.
                    const score = @as(u32, v) + @min(sdiff / 16, 400);
                    if (score > best_score) {
                        best_score = score;
                        best_y = y;
                    }
                }
                if (best_y) |by| {
                    anchors[anchor_count] = @intCast(by);
                    anchor_count += 1;
                }
            }
            if (anchor_count >= 8) break;
        }
        if (anchor_count < 4) return null;

        const max_step: i32 = @max(@as(i32, 16), @divTrunc(h_i32 * 7, 8));

        // Pick up to 16 evenly spaced anchors for the full 1px-precision scan so
        // 1px-sharp text lines never miss an odd-pixel alignment basin.
        var scan_anchors: [16]i32 = undefined;
        var scan_count: usize = 0;
        if (anchor_count <= 16) {
            @memcpy(scan_anchors[0..anchor_count], anchors[0..anchor_count]);
            scan_count = anchor_count;
        } else {
            for (0..16) |k| {
                scan_anchors[k] = anchors[(k * anchor_count) / 16];
            }
            scan_count = 16;
        }
        const scan_min: usize = @max(4, scan_count / 4);

        // Full 1px scan to locate top 5 separated candidate basins.
        var top_deltas = [_]i32{ 0, 0, 0, 0, 0 };
        var top_errs = [_]u32{ 100000, 100000, 100000, 100000, 100000 };

        var d: i32 = -max_step;
        while (d <= max_step) : (d += 1) {
            if (d == 0) continue;
            const err = self.score_anchors(d, scan_anchors[0..scan_count], scan_min);
            if (err >= 100000) continue;

            var merged = false;
            for (0..5) |k| {
                if (top_errs[k] < 100000 and @abs(top_deltas[k] - d) <= 6) {
                    if (err < top_errs[k]) {
                        top_errs[k] = err;
                        top_deltas[k] = d;
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                var worst_k: usize = 0;
                for (1..5) |k| {
                    if (top_errs[k] > top_errs[worst_k]) worst_k = k;
                }
                if (err < top_errs[worst_k]) {
                    top_errs[worst_k] = err;
                    top_deltas[worst_k] = d;
                }
            }
        }

        // Dense 48-row verification (+-2px) around each top basin to eliminate
        // accidental small-overlap anchor coincidences.
        var best_delta: i32 = 0;
        var best_err: u32 = 100000;
        var second_err: u32 = 100000;

        for (0..5) |k| {
            if (top_errs[k] >= 100000) continue;
            const center = top_deltas[k];
            var off: i32 = -2;
            while (off <= 2) : (off += 1) {
                const cand = center + off;
                if (cand == 0 or cand < -max_step or cand > max_step) continue;
                const err = self.verify_delta_dense16(cand);
                if (err >= 100000) continue;
                if (err < best_err) {
                    if (@abs(cand - best_delta) >= 6 and best_err < second_err) {
                        second_err = best_err;
                    }
                    best_err = err;
                    best_delta = cand;
                } else if (@abs(cand - best_delta) >= 6 and err < second_err) {
                    second_err = err;
                }
            }
        }
        for (0..5) |k| {
            if (top_errs[k] >= 100000 or @abs(top_deltas[k] - best_delta) < 6) continue;
            const e = self.verify_delta_dense16(top_deltas[k]);
            if (e < second_err) second_err = e;
        }

        // err is scaled by 16 (mean_per_sample * 16).
        // Require <= 12.0 mean error (192) and clear margin over runner-up.
        if (best_delta == 0 or best_err > 192) return null;
        const margin_ok = (second_err >= best_err + (best_err * 35) / 100 + 40) or
            (best_err <= 48 and second_err >= best_err + 28);
        if (!margin_ok) return null;

        // Make sure the matched offset genuinely beats static delta=0.
        const zero_err = self.verify_delta_dense16(0);
        if (zero_err < best_err + 32) return null;

        return best_delta;
    }

    // Score a candidate displacement across anchor rows using trimmed-row mean.
    // Returns mean trimmed per-sample SAD * 16.
    fn score_anchors(self: *const Stitcher, delta: i32, anchors: []const i32, min_need: usize) u32 {
        const new_pos = self.last_pos + delta;
        var row_errs: [36]u32 = undefined;
        var used: usize = 0;
        for (anchors) |ay| {
            const cr = new_pos + ay;
            if (cr < self.body_top or cr >= self.body_bottom) continue;
            const phys: usize = @intCast(self.origin_row + cr);
            const cur_s = self.frame_sigs[@as(usize, @intCast(ay)) * SIG_COLS ..][0..SIG_COLS];
            const can_s = self.canvas_sigs[phys * SIG_COLS ..][0..SIG_COLS];
            row_errs[used] = (row_trimmed_sad(cur_s, can_s) * 16) / 48;
            used += 1;
            if (used == row_errs.len) break;
        }
        if (used < @max(min_need, 5)) return 100000;
        return trimmed_row_mean(row_errs[0..used]);
    }

    // Detect fixed/sticky header at the top and fixed/sticky footer at the bottom
    // by comparing rows that moved with `delta` against rows that stayed pinned.
    fn update_sticky_margins(self: *Stitcher, delta: i32) void {
        const h_i32: i32 = @intCast(self.height);
        const abs_d: i32 = @intCast(@abs(delta));
        const max_bar = @min(@divTrunc(h_i32, 3), h_i32 - abs_d - 16);
        if (max_bar < 8) return;

        // Detect top sticky bar: when delta > 0, truly scrolling row y matches prev[y + delta].
        // When delta < 0, truly scrolling row y matches prev[y + delta] for y >= abs_d, so
        // only measure top sticky reliably on downward scrolls and bottom sticky on either.
        if (delta > 0) {
            var top_end: i32 = 0;
            var good_run: i32 = 0;
            var y: i32 = 0;
            while (y < max_bar) : (y += 1) {
                const yu: usize = @intCast(y);
                const shifted: usize = @intCast(y + delta);
                const cur_s = self.frame_sigs[yu * SIG_COLS ..][0..SIG_COLS];
                const prev_same = self.prev_sigs[yu * SIG_COLS ..][0..SIG_COLS];
                const prev_shift = self.prev_sigs[shifted * SIG_COLS ..][0..SIG_COLS];
                const err_move = row_trimmed_sad(cur_s, prev_shift) / 48;
                const err_stay = row_trimmed_sad(cur_s, prev_same) / 48;
                if (err_move <= 10 and err_move + 3 < err_stay) {
                    good_run += 1;
                    if (good_run >= 4) break;
                } else {
                    good_run = 0;
                    if (err_move > 12 and (err_stay <= 10 or err_stay + 4 < err_move)) {
                        top_end = y + 1;
                    }
                }
            }
            if (top_end >= 8 and top_end <= max_bar) {
                if (top_end > self.sticky_top) {
                    self.sticky_top = top_end;
                    if (self.body_top < self.top_row + self.sticky_top) {
                        self.body_top = @min(self.body_bottom, self.top_row + self.sticky_top);
                    }
                }
            }

            // Detect bottom sticky bar: in previous frame, rows y >= H - sb were pinned,
            // so in current frame, prev[y] does NOT appear shifted up at cur[y - delta].
            var bot_rows: i32 = 0;
            good_run = 0;
            var k: i32 = 0;
            while (k < max_bar) : (k += 1) {
                const y_prev: usize = @intCast(h_i32 - 1 - k);
                const y_curr: usize = @intCast(h_i32 - 1 - k - delta);
                const prev_s = self.prev_sigs[y_prev * SIG_COLS ..][0..SIG_COLS];
                const cur_same = self.frame_sigs[y_prev * SIG_COLS ..][0..SIG_COLS];
                const cur_shift = self.frame_sigs[y_curr * SIG_COLS ..][0..SIG_COLS];
                const err_move = row_trimmed_sad(cur_shift, prev_s) / 48;
                const err_stay = row_trimmed_sad(cur_same, prev_s) / 48;
                if (err_move <= 10 and err_move + 3 < err_stay) {
                    good_run += 1;
                    if (good_run >= 4) break;
                } else {
                    good_run = 0;
                    if (err_move > 12 and (err_stay <= 10 or err_stay + 4 < err_move)) {
                        bot_rows = k + 1;
                    }
                }
            }
            if (bot_rows >= 8 and bot_rows <= max_bar) {
                if (bot_rows > self.sticky_bottom) {
                    self.sticky_bottom = bot_rows;
                    const limit = self.bottom_row - self.sticky_bottom;
                    if (self.body_bottom > limit) {
                        self.body_bottom = @max(self.body_top, limit);
                    }
                }
            }
        }
        // Always guarantee at least half the viewport remains active scrolling body.
        const max_sum = @divTrunc(h_i32, 2);
        if (self.sticky_top + self.sticky_bottom > max_sum) {
            self.sticky_top = @min(self.sticky_top, @divTrunc(max_sum, 2));
            self.sticky_bottom = @min(self.sticky_bottom, max_sum - self.sticky_top);
        }
    }

    // Feed a new captured frame into the stitcher; returns true if matched and merged.
    pub fn feed_frame(self: *Stitcher, frame: [*]const u32, stride_pixels: usize) bool {
        if (self.full or stride_pixels < self.width) return false;
        self.analyze_frame(frame, stride_pixels);

        if (!self.started) {
            for (0..self.height) |y| {
                self.store_row(
                    @intCast(y),
                    frame + y * stride_pixels,
                    self.frame_hashes[y * STRIP_COUNT ..],
                    self.frame_sigs[y * SIG_COLS ..],
                );
            }
            self.top_row = 0;
            self.bottom_row = @intCast(self.height);
            self.body_top = 0;
            self.body_bottom = @intCast(self.height);
            self.last_pos = 0;
            self.started = true;
            @memcpy(self.prev_hashes, self.frame_hashes);
            @memcpy(self.prev_sigs, self.frame_sigs);
            return true;
        }

        // Skip duplicate frames where almost every row signature is unchanged.
        var static_rows: usize = 0;
        for (0..self.height) |y| {
            const cur_s = self.frame_sigs[y * SIG_COLS ..][0..SIG_COLS];
            const prev_s = self.prev_sigs[y * SIG_COLS ..][0..SIG_COLS];
            if (row_full_sad(cur_s, prev_s) <= 2 * SIG_COLS) static_rows += 1;
        }
        if (static_rows * 100 >= self.height * 97) {
            self.lost = false;
            return false;
        }

        const matched_delta = self.match_exact_hash() orelse self.match_robust_sad();
        const best_delta = matched_delta orelse {
            self.lost = true;
            return false;
        };

        self.lost = false;
        self.update_sticky_margins(best_delta);

        const h_i32: i32 = @intCast(self.height);
        const st = self.sticky_top;
        const sb = self.sticky_bottom;
        const new_pos = self.last_pos + best_delta;
        const new_top = @min(self.top_row, new_pos);
        const new_bottom = @max(self.bottom_row, new_pos + h_i32);

        self.reserve_rows(new_top, new_bottom) catch {
            self.full = true;
            return false;
        };

        // Write newly revealed scrolling body rows, overwriting any previously
        // stamped sticky footer/header that is now superseded by real content.
        var y: i32 = st;
        while (y < h_i32 - sb) : (y += 1) {
            const target_r = new_pos + y;
            if (target_r < self.body_top or target_r >= self.body_bottom) {
                const yu: usize = @intCast(y);
                self.store_row(
                    target_r,
                    frame + yu * stride_pixels,
                    self.frame_hashes[yu * STRIP_COUNT ..],
                    self.frame_sigs[yu * SIG_COLS ..],
                );
            }
        }
        if (new_pos + st < self.body_top) self.body_top = new_pos + st;
        if (new_pos + h_i32 - sb > self.body_bottom) self.body_bottom = new_pos + h_i32 - sb;

        // Keep sticky header once at the very top and fresh sticky footer at the very bottom.
        if (st > 0 and new_pos <= new_top) {
            var hy: i32 = 0;
            while (hy < st) : (hy += 1) {
                const yu: usize = @intCast(hy);
                self.store_row(
                    new_top + hy,
                    frame + yu * stride_pixels,
                    self.frame_hashes[yu * STRIP_COUNT ..],
                    self.frame_sigs[yu * SIG_COLS ..],
                );
            }
        }
        if (sb > 0 and new_pos + h_i32 >= new_bottom) {
            var fy: i32 = h_i32 - sb;
            while (fy < h_i32) : (fy += 1) {
                const yu: usize = @intCast(fy);
                self.store_row(
                    new_bottom - (h_i32 - fy),
                    frame + yu * stride_pixels,
                    self.frame_hashes[yu * STRIP_COUNT ..],
                    self.frame_sigs[yu * SIG_COLS ..],
                );
            }
        }

        self.top_row = new_top;
        self.bottom_row = new_bottom;
        self.last_pos = new_pos;
        @memcpy(self.prev_hashes, self.frame_hashes);
        @memcpy(self.prev_sigs, self.frame_sigs);
        return true;
    }
};

fn synth_doc_row(y: usize, x: usize) u32 {
    // Rich deterministic non-repeating page texture simulating text lines & blocks.
    const band = y / 22;
    const in_line = (y % 22) >= 4 and (y % 22) < 16;
    if (!in_line) return 0xFFF4F6F8;
    const h = @as(u32, @truncate((band *% 2654435761) ^ ((x / 7) *% 2246822519) ^ ((y % 22) *% 3266489917)));
    if ((h & 7) < 3 and x >= 24 and x < 360) {
        const v: u32 = 24 + ((h >> 8) & 0x3F);
        return 0xFF000000 | (v << 16) | (v << 8) | v;
    }
    return 0xFFF4F6F8;
}

test "stitcher lossless bidirectional scroll" {
    const cpu = @import("cpu.zig");
    _ = cpu.init_dispatch();
    const alloc = std.testing.allocator;
    const w: usize = 400;
    const h: usize = 300;
    var st = try Stitcher.init(alloc, w, h);
    defer st.deinit();

    const frame = try alloc.alloc(u32, w * h);
    defer alloc.free(frame);

    const offsets = [_]usize{ 200, 320, 460, 340, 120 };
    for (offsets) |off| {
        for (0..h) |y| {
            for (0..w) |x| frame[y * w + x] = synth_doc_row(off + y, x);
        }
        try std.testing.expect(st.feed_frame(frame.ptr, w));
    }
    // Span covered: [120 .. 460 + 300) = 640 rows
    try std.testing.expectEqual(@as(usize, 640), st.total_rows());
}

test "stitcher noisy subpixel scroll and localized animation fallback" {
    const cpu = @import("cpu.zig");
    _ = cpu.init_dispatch();
    const alloc = std.testing.allocator;
    const w: usize = 400;
    const h: usize = 300;
    var st = try Stitcher.init(alloc, w, h);
    defer st.deinit();

    const frame = try alloc.alloc(u32, w * h);
    defer alloc.free(frame);

    const offsets = [_]usize{ 0, 115, 230, 355 };
    for (offsets, 0..) |off, fi| {
        for (0..h) |y| {
            for (0..w) |x| {
                var px = synth_doc_row(off + y, x);
                // Add per-frame +/- 3 luma jitter on every pixel so exact hash fails.
                const jitter: i32 = @as(i32, @intCast((fi * 5 + x + y) % 7)) - 3;
                const b = std.math.clamp(@as(i32, @intCast(px & 0xFF)) + jitter, 0, 255);
                const g = std.math.clamp(@as(i32, @intCast((px >> 8) & 0xFF)) + jitter, 0, 255);
                const r = std.math.clamp(@as(i32, @intCast((px >> 16) & 0xFF)) + jitter, 0, 255);
                px = 0xFF000000 | (@as(u32, @intCast(r)) << 16) | (@as(u32, @intCast(g)) << 8) | @as(u32, @intCast(b));
                // Overlay a bright localized animated box on the right 18% of every frame.
                if (x >= 310 and x < 380) {
                    px = if (fi % 2 == 0) 0xFFFF3030 else 0xFF20E040;
                }
                frame[y * w + x] = px;
            }
        }
        try std.testing.expect(st.feed_frame(frame.ptr, w));
        try std.testing.expect(!st.lost);
    }
    try std.testing.expectEqual(@as(usize, 355 + h), st.total_rows());
}

test "stitcher deduplicates sticky header and sticky footer" {
    const cpu = @import("cpu.zig");
    _ = cpu.init_dispatch();
    const alloc = std.testing.allocator;
    const w: usize = 400;
    const h: usize = 360;
    const hdr_h: usize = 48;
    const ftr_h: usize = 56;
    var st = try Stitcher.init(alloc, w, h);
    defer st.deinit();

    const frame = try alloc.alloc(u32, w * h);
    defer alloc.free(frame);

    const offsets = [_]usize{ 0, 120, 240, 360 };
    for (offsets) |off| {
        for (0..h) |y| {
            for (0..w) |x| {
                if (y < hdr_h) {
                    // Distinct dark-blue sticky top navbar.
                    frame[y * w + x] = 0xFF183058;
                } else if (y >= h - ftr_h) {
                    // Distinct warm-orange sticky bottom chat composer.
                    frame[y * w + x] = 0xFFDD6611;
                } else {
                    frame[y * w + x] = synth_doc_row(off + y, x);
                }
            }
        }
        try std.testing.expect(st.feed_frame(frame.ptr, w));
        try std.testing.expect(!st.lost);
    }
    try std.testing.expectEqual(@as(usize, 360 + h), st.total_rows());
    const out = st.result_pixels();
    // Top sticky header kept at top, bottom sticky footer kept at bottom.
    try std.testing.expectEqual(@as(u32, 0xFF183058), out[10 * w + 100]);
    try std.testing.expectEqual(@as(u32, 0xFFDD6611), out[(st.total_rows() - 10) * w + 100]);
    // Middle rows where earlier footers once sat must now contain real body, NEVER footer orange!
    for (hdr_h + 4..st.total_rows() - ftr_h - 4) |ry| {
        try std.testing.expect(out[ry * w + 100] != 0xFFDD6611);
        try std.testing.expect(out[ry * w + 100] != 0xFF183058);
    }
}

