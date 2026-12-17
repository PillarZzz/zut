//
// prefs_ui.zig
//
// Shared pixel-exact Preferences canvas renderer and interaction controller
// faithfully replicating original sniplite's preferences_style.inc, ripple.c,
// and preferences_pages.inc across macOS and Windows with zero duplicate UI code.
//

const std = @import("std");
const builtin = @import("builtin");
const types = @import("types.zig");
const draw = @import("draw.zig");
const pixel = @import("pixel.zig");
const config = @import("config.zig");
const i18n = @import("i18n.zig");
const icons = @import("icons.zig");
const toolbar = @import("toolbar.zig");
const glyphs = @import("prefs_glyphs.zig");

const Rect = types.Rect;
const NavGlyph = glyphs.NavGlyph;

pub const RIPPLE_MS: f64 = 320.0;

// OS host action codes returned by mouse clicks on native-action buttons.
pub const HostAction = enum(u32) {
    none = 0,
    open_github = 1,
    open_config_dir = 2,
    open_ini_file = 3,
    check_update = 8,
    choose_save_dir = 9,
    choose_rec_dir = 10,
    choose_config_dir = 11,
    install_update = 12,
    manual_update = 13,
    install_ocr = 14,
    remove_ocr = 15,
    apply_apps = 16,
    reset_apps = 17,
    apply_translate = 18,
    reset_translate = 19,
    test_translate = 20,
};

// Exact palette computed by pref_palette() in preferences_style.inc.
pub const PrefPalette = struct {
    paper: u32,
    rail: u32,
    ink: u32,
    muted: u32,
    field: u32,
    selected: u32,
    is_dark: bool,

    pub fn from_theme(is_dark: bool) PrefPalette {
        const paper: u32 = if (is_dark) 0x222323 else 0xFFFFFF;
        const rail: u32 = if (is_dark) 0x1B1C1C else 0xF4F5F4;
        const ink: u32 = if (is_dark) 0xEEEFEE else 0x202221;
        return .{
            .paper = paper,
            .rail = rail,
            .ink = ink,
            .muted = glyphs.tone_rgb(paper, ink, 171),
            .field = glyphs.tone_rgb(paper, ink, 16),
            .selected = glyphs.tone_rgb(rail, ink, 25),
            .is_dark = is_dark,
        };
    }
};

const WidgetKind = enum(u8) {
    nav,
    title,
    heading,
    text,
    checkbox,
    radio,
    combo,
    button,
    hotkey,
    help,
};

const WidgetId = enum(u16) {
    none = 0,
    // Navigation pages 0..9
    nav_general = 10,
    nav_capture = 11,
    nav_pin = 12,
    nav_record = 13,
    nav_picker = 14,
    nav_ocr = 15,
    nav_hotkeys = 16,
    nav_permissions = 17,
    nav_update = 18,
    nav_about = 19,
    nav_toolbar = 20,
    // Toolbar customization
    tb_select_all = 850,
    // General
    lang_combo = 100,
    theme_combo = 101,
    show_tray = 102,
    autostart = 103,
    open_capture = 104,
    open_cfg_dir = 105,
    open_cfg_ini = 106,
    choose_config_dir = 107,
    // Capture
    also_save = 200,
    name_rule = 201,
    app_name = 202,
    exit_ask = 203,
    detect_mode = 204,
    rotate_sel = 205,
    remember_tools = 206,
    uniform_arrow = 207,
    engine_primary = 208,
    engine_gdi = 209,
    choose_save_dir = 210,
    app_title = 211,
    hdr_output = 212,
    image_format = 213,
    // Pin
    pin_top = 300,
    pin_text = 301,
    // Record
    rec_follow = 400,
    rec_custom = 401,
    rec_format = 402,
    rec_fps = 403,
    rec_quality = 404,
    rec_border = 405,
    rec_cursor = 406,
    rec_jump_keys = 407,
    choose_rec_dir = 408,
    rec_rate = 409,
    rec_audio = 410,
    rec_click_fx = 411,
    // Color Picker
    pick_hex = 500,
    pick_rgb = 501,
    pick_live = 502,
    pick_jump_keys = 503,
    // OCR & Translation
    ocr_enabled = 600,
    ocr_table = 601,
    ocr_install,
    ocr_remove,
    tr_preset = 610,
    tr_lang,
    tr_apply,
    tr_test,
    // Hotkeys
    hk_slot_0 = 700,
    hk_slot_1 = 701,
    hk_slot_2 = 702,
    hk_slot_3 = 703,
    hk_slot_4 = 704,
    hk_slot_5 = 705,
    hk_slot_6 = 706,
    hk_slot_7 = 707,
    hk_slot_8 = 708,
    hk_slot_9 = 709,
    hk_slot_10 = 710,
    hk_slot_11 = 711,
    hk_copy,
    hk_save,
    hk_pin,
    hk_ocr,
    hk_ocr_copy,
    hk_translate,
    hk_long,
    hk_record,
    hk_gif,
    hk_size,
    hk_undo,
    hk_redo,
    hk_all,
    hk_rect,
    hk_ellipse,
    hk_line,
    hk_arrow,
    hk_pen,
    hk_marker,
    hk_mosaic,
    hk_text,
    hk_number,
    hk_spot,
    hk_lens,
    hk_color,
    hk_fullscreen = 750,
    apps_apply,
    // Update & About
    upd_check = 900,
    upd_install,
    upd_auto,
    upd_manual,
    about_github = 950,
    restore_defaults = 999,
};

const Widget = struct {
    kind: WidgetKind = .text,
    id: WidgetId = .none,
    rect: Rect = .{},
    label: []const u8 = "",
    value_text: []const u8 = "",
    hint: []const u8 = "",
    glyph: NavGlyph = .general,
    checked: bool = false,
    selected: bool = false,
    enabled: bool = true,
    choices: []const []const u8 = &.{},
    choice_idx: usize = 0,
    in_rail: bool = false,
};

const RippleState = struct {
    active: bool = false,
    widget_id: WidgetId = .none,
    click_x: f32 = 0.0,
    click_y: f32 = 0.0,
    began_ms: f64 = 0.0,
};

const NAV_ORDER = [_]u32{ 0, 1, 10, 2, 3, 4, 5, 6, 7, 8, 9 };

fn page_title_id(page: u32) i18n.StringId {
    return if (page == 10) .page_toolbar else @fromBackingInt(@intCast(@min(page, 9)));
}

fn page_glyph(page: u32) NavGlyph {
    return if (page == 10) .toolbar else @fromBackingInt(@intCast(@min(page, 9)));
}

fn toolbar_slot_label(locale: i18n.Locale, slot: u8) []const u8 {
    return switch (@as(config.ToolbarSlot, @fromBackingInt(@min(slot, config.TOOLBAR_SLOT_COUNT - 1)))) {
        .shape => locale.tr(.toolbar_shape),
        .stroke => locale.tr(.toolbar_stroke),
        .brush => locale.tr(.toolbar_brush),
        .mosaic => locale.tr(.mosaic),
        .text => locale.tr(.text),
        .number => locale.tr(.number),
        .spot => locale.tr(.spotlight),
        .lens => locale.tr(.magnifier),
        .undo => locale.tr(.undo),
        .redo => locale.tr(.redo),
        .long => locale.tr(.long_screenshot),
        .rec => locale.tr(.record_screen),
        .ocr => locale.tr(.ocr_text),
        .ocr_copy => locale.tr(.ocr_copy),
        .translate => locale.tr(.translate_screenshot),
        .pin => locale.tr(.pin_clipboard),
        .save => locale.tr(.save),
        .close => locale.tr(.toolbar_cancel),
        .ok => locale.tr(.toolbar_ok),
    };
}

fn rubberband(overshoot: f32, dim: f32) f32 {
    const c: f32 = 0.55;
    const d = @max(dim, 1.0);
    return (overshoot * d * c) / (d + c * @abs(overshoot));
}

fn step_spring(pos: *f32, vel: *f32, target: f32, response: f32, damping: f32, dt: f32) bool {
    const omega = (2.0 * std.math.pi) / @max(response, 0.05);
    const k = omega * omega;
    const c = 2.0 * damping * omega;
    var rem = std.math.clamp(dt, 0.001, 0.05);
    while (rem > 0.0001) {
        const h = @min(rem, 0.004);
        const acc = -k * (pos.* - target) - c * vel.*;
        vel.* += acc * h;
        pos.* += vel.* * h;
        rem -= h;
    }
    if (@abs(pos.* - target) < 0.12 and @abs(vel.*) < 1.0) {
        pos.* = target;
        vel.* = 0.0;
        return false;
    }
    return true;
}

const ToolbarGrid = struct {
    x: i32 = 0,
    top_content: i32 = 0,
    card_w: i32 = 220,
    card_h: i32 = 42,
    col_gap: i32 = 10,
    row_gap: i32 = 8,
    pane_w: i32 = 460,

    fn cell_x(self: ToolbarGrid, pos: usize) f32 {
        const col: i32 = @intCast(pos % 2);
        return @floatFromInt(self.x + col * (self.card_w + self.col_gap));
    }

    fn cell_y(self: ToolbarGrid, pos: usize) f32 {
        const row: i32 = @intCast(pos / 2);
        return @floatFromInt(self.top_content + row * (self.card_h + self.row_gap));
    }

    fn cell_rect_screen(self: ToolbarGrid, pos: usize, scroll_y: i32) Rect {
        const cx: i32 = @intFromFloat(@round(self.cell_x(pos)));
        const cy: i32 = @as(i32, @intFromFloat(@round(self.cell_y(pos)))) - scroll_y;
        return .{ .left = cx, .top = cy, .right = cx + self.card_w, .bottom = cy + self.card_h };
    }

    fn total_height(self: ToolbarGrid) i32 {
        const rows: i32 = (config.TOOLBAR_SLOT_COUNT + 1) / 2;
        return rows * self.card_h + (rows - 1) * self.row_gap;
    }

    fn pos_from_center(self: ToolbarGrid, cx: f32, cy_content: f32) usize {
        const stride_x: f32 = @floatFromInt(@max(1, self.card_w + self.col_gap));
        const stride_y: f32 = @floatFromInt(@max(1, self.card_h + self.row_gap));
        const fx = (cx - @as(f32, @floatFromInt(self.x))) / stride_x;
        const fy = (cy_content - @as(f32, @floatFromInt(self.top_content))) / stride_y;
        const col: usize = if (fx >= 0.5) 1 else 0;
        const max_row: i32 = (config.TOOLBAR_SLOT_COUNT + 1) / 2 - 1;
        const row: usize = @intCast(std.math.clamp(@as(i32, @intFromFloat(@floor(fy))), 0, max_row));
        return @min(row * 2 + col, config.TOOLBAR_SLOT_COUNT - 1);
    }
};

const ToolbarDragState = struct {
    initialized: bool = false,
    layout_x: i32 = 0,
    layout_w: i32 = 0,
    layout_scale: f32 = 0.0,
    anim_x: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    anim_y: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    vel_x: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    vel_y: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    lift: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    lift_v: [config.TOOLBAR_SLOT_COUNT]f32 = @splat(0.0),
    hovered_slot: i8 = -1,
    hovered_on_check: bool = false,
    hovered_on_grip: bool = false,
    pressed_slot: i8 = -1,
    pressed_on_check: bool = false,
    pressed_on_grip: bool = false,
    dragging_slot: i8 = -1,
    press_x: f32 = 0.0,
    press_y: f32 = 0.0,
    grab_dx: f32 = 0.0,
    grab_dy: f32 = 0.0,
    ptr_x: f32 = 0.0,
    ptr_y: f32 = 0.0,
    prev_ptr_x: f32 = 0.0,
    prev_ptr_y: f32 = 0.0,
    prev_ptr_ms: f64 = 0.0,
    ptr_vx: f32 = 0.0,
    ptr_vy: f32 = 0.0,
    reordered: bool = false,
    last_frame_ms: f64 = 0.0,
};

// Complete state for the shared custom-drawn Preferences canvas.
pub const PrefsUi = struct {
    active_page: u32 = 0,
    scroll_y: i32 = 0,
    max_scroll: i32 = 0,
    hovered_id: WidgetId = .none,
    hovered_help_idx: i32 = -1,
    open_combo_id: WidgetId = .none,
    hovered_combo_row: i32 = -1,
    recording_hk_slot: i32 = -1,
    hotkey_conflict: bool = false,
    hotkey_reserved: bool = false,
    editor_labels: [config.EDITOR_COUNT][32]u8 = undefined,
    unavailable_hotkeys: u32 = 0,
    dragging_scroll: bool = false,
    drag_offset: i32 = 0,
    version_label: [96]u8 = undefined,
    choice_labels: [24][]const u8 = undefined,
    choice_count: usize = 0,
    editing_rate: bool = false,
    rate_buf: [8]u8 = @splat(0),
    rate_len: usize = 0,
    config_path: [1024]u8 = @splat(0),
    ripple: RippleState = .{},
    ocr_state: c_int = 0,
    include_permissions_page: bool = (builtin.os.tag == .macos),
    click_effects_available: bool = true,
    last_width: i32 = 740,
    last_height: i32 = 520,
    last_scale: f32 = 1.0,
    permission_rect: Rect = .{},
    apps_rect: Rect = .{},
    tr_rects: [3]Rect = @splat(.{}),
    tb_preview_rect: Rect = .{},
    tb_grid: ToolbarGrid = .{},
    tb_drag: ToolbarDragState = .{},
    update: @import("update.zig").State = .{},
    // push() writes each slot before advancing the readable prefix.
    widgets: [96]Widget = undefined,
    widget_count: usize = 0,

    // Scale logical 96-DPI DIP units to physical pixels.
    inline fn dip(scale: f32, v: f32) i32 {
        return @intFromFloat(@round(v * scale));
    }

    // Dismiss temporary input modes when the host window loses focus.
    pub fn blur(self: *PrefsUi) void {
        self.open_combo_id = .none;
        self.hovered_id = .none;
        self.hovered_combo_row = -1;
        self.hovered_help_idx = -1;
        self.recording_hk_slot = -1;
        self.dragging_scroll = false;
        self.editing_rate = false;
        self.hotkey_conflict = false;
        self.hotkey_reserved = false;
        self.tb_drag.hovered_slot = -1;
        self.tb_drag.hovered_on_check = false;
        self.tb_drag.hovered_on_grip = false;
        self.tb_drag.pressed_slot = -1;
        self.tb_drag.dragging_slot = -1;
    }

    // Switch active page and reset scroll/dropdown state.
    pub fn set_page(self: *PrefsUi, page_index: u32) void {
        self.active_page = @min(page_index, 10);
        self.scroll_y = 0;
        self.tb_drag.initialized = false;
        self.blur();
    }

    // Append a widget into the layout array safely.
    fn push(self: *PrefsUi, w: Widget) void {
        if (self.widget_count < self.widgets.len) {
            self.widgets[self.widget_count] = w;
            self.widget_count += 1;
        }
    }

    // Rebuild the exact 1:1 widget tree for the current page, viewport, and DPI scale.
    pub fn layout(self: *PrefsUi, cfg: *const config.Config, platform: *const types.Platform, width: i32, height: i32, scale: f32) void {
        self.last_width = width;
        self.last_height = height;
        self.last_scale = scale;
        self.widget_count = 0;
        self.permission_rect = .{};
        self.apps_rect = .{};
        self.tr_rects = @splat(.{});
        self.tb_preview_rect = .{};

        const locale = i18n.Locale{ .language = cfg.active_language() };
        self.choice_count = 0;
        const rail_w = @min(dip(scale, 146), @max(dip(scale, 84), @divTrunc(width, 4)));
        const nav_pad_x = dip(scale, 6);
        const nav_h = @min(dip(scale, 39), @max(1, @divTrunc(height - dip(scale, 12), if (self.include_permissions_page) @as(i32, 11) else 10)));

        var ny = dip(scale, 6);
        for (NAV_ORDER) |page| {
            if (page == 7 and !self.include_permissions_page) continue;
            self.push(.{
                .kind = .nav,
                .id = @fromBackingInt(@intCast(@backingInt(WidgetId.nav_general) + page)),
                .rect = .{ .left = nav_pad_x, .top = ny, .right = rail_w - nav_pad_x, .bottom = ny + nav_h },
                .label = locale.tr(page_title_id(page)),
                .glyph = page_glyph(page),
                .selected = self.active_page == page,
                .in_rail = true,
            });
            ny += nav_h;
        }

        // Right-hand scrollable paper pane layout matching preferences_pages.inc.
        const pad = dip(scale, 26);
        const x0 = rail_w + pad;
        const pane_w = @max(width - rail_w - pad * 2 - dip(scale, 17), dip(scale, 240));
        const gap = dip(scale, 5);
        const row_h = dip(scale, 31);
        const btn_w = @min(pane_w, dip(scale, 230));
        const split = @min(@divTrunc(pane_w * 46, 100), dip(scale, 230));
        const field_w = @min(pane_w - split, dip(scale, 370));
        var y = dip(scale, 18) - self.scroll_y;

        // Page title (23pt semibold).
        const page_title = locale.tr(page_title_id(self.active_page));
        self.push(.{
            .kind = .title,
            .rect = .{ .left = x0, .top = y, .right = x0 + pane_w, .bottom = y + dip(scale, 36) },
            .label = page_title,
        });
        y += dip(scale, 41);

        const output_opts = [_][]const u8{ "SDR", "HDR (PNG)" };
        const image_opts = [_][]const u8{ "PNG", "JPG" };
        const name_opts = [_][]const u8{ "zut_yyyy-MM-dd_HH-mm-ss", "zut_yyyyMMdd_HHmmss", "Screenshot_yyyy-MM-dd_HH-mm-ss", "Screenshot_yyyyMMdd_HHmmss", "yyyy-MM-dd_HH-mm-ss", "yyyyMMdd_HHmmss", "yyyyMMddHHmmss" };
        const fmt_opts = [_][]const u8{ "MP4 (H.264)", "GIF", "WMV (WMV9)" };
        const fps_opts: [config.RECORD_FPS.len][]const u8 = comptime blk: {
            var opts: [config.RECORD_FPS.len][]const u8 = undefined;
            for (config.RECORD_FPS, 0..) |rate, i| opts[i] = std.fmt.comptimePrint("{d} FPS", .{rate});
            break :blk opts;
        };

        switch (self.active_page) {
            0 => {
                // PG_GENERAL
                y += dip(scale, 12);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.interface));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .lang_combo, locale.tr(.language), self.languages(locale), @intCast(@backingInt(cfg.language)));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .theme_combo, locale.tr(.theme), self.options(locale, &.{ .ui_auto, .light, .dark }), @intCast(@backingInt(cfg.theme)));

                y += dip(scale, 10);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.startup));
                self.add_check_help(platform, x0, &y, pane_w, row_h, gap, scale, .show_tray, if (self.include_permissions_page) locale.tr(.show_menu_bar_icon) else locale.tr(.show_tray_icon), cfg.show_tray_icon, if (self.include_permissions_page) locale.tr(.right_click_a_pin_to) else locale.tr(.right_click_a_pin_to_other));
                self.add_check(x0, &y, pane_w, row_h, gap, .autostart, locale.tr(.launch_at_system_login), cfg.autostart);
                self.add_check_help(platform, x0, &y, pane_w, row_h, gap, scale, .open_capture, locale.tr(.start_capture_immediately_when_launched), cfg.open_capture_on_launch, locale.tr(.launch_to_capture_login_starts));

                y += dip(scale, 10);
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.configuration), locale.tr(.load_existing_settings_or_copy));
                if (self.config_path[0] != 0) self.add_path(x0, &y, pane_w, row_h, gap, scale, .choose_config_dir, std.mem.sliceTo(&self.config_path, 0), locale);
                self.add_button_pair(x0, &y, pane_w, row_h, gap, scale, .open_cfg_dir, locale.tr(.open_config_folder), .open_cfg_ini, locale.tr(.open_config_file));
            },
            1 => {
                // PG_CAPTURE
                self.add_path(x0, &y, pane_w, row_h, gap, scale, .choose_save_dir, cfg.output_dir(false), locale);
                self.add_check(x0, &y, pane_w, row_h, gap, .also_save, locale.tr(.also_save_to_file_when), cfg.also_save_on_copy);
                self.add_combo(x0, &y, split, field_w, row_h, gap, .image_format, std.mem.span(i18n.text(cfg.active_language(), .pref_image_format)), &image_opts, @intFromBool(cfg.default_format == .jpeg));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .hdr_output, locale.tr(.hdr_output_mode), &output_opts, @intFromBool(cfg.hdr_output));
                y += dip(scale, 12);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.file_name));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .name_rule, locale.tr(.file_naming), &name_opts, @intCast(@min(cfg.file_name_rule, 6)));
                self.add_check(x0, &y, split - gap, row_h, gap, .app_name, locale.tr(.prefix_file_name_with), cfg.app_name_prefix);
                y -= row_h + gap;
                self.add_combo(x0, &y, split, field_w, row_h, gap, .app_title, "", self.options(locale, &.{ .app_name, .window_title }), @intCast(cfg.app_title_mode));
                self.widgets[self.widget_count - 1].enabled = cfg.app_name_prefix;

                y += dip(scale, 10);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.capture_behavior));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .exit_ask, locale.tr(.exit_confirmation), self.options(locale, &.{ .never, .ask_on_esc, .ask_on_right_click, .ask_on_both }), @intCast(@backingInt(cfg.exit_ask)));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .detect_mode, locale.tr(.auto_detection), self.options(locale, &.{ .windows_controls, .whole_windows, .smart_ui_elements }), @intCast(@backingInt(cfg.detect_mode)));
                self.add_check(x0, &y, pane_w, row_h, gap, .rotate_sel, locale.tr(.allow_rotating_capture_selection), cfg.rotate_selection);
                self.add_check(x0, &y, pane_w, row_h, gap, .remember_tools, locale.tr(.remember_last_annotation_tool_styles), cfg.remember_tools);

                if (!self.include_permissions_page) {
                    y += dip(scale, 10);
                    self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.mode), locale.tr(.use_fast_dxgi_by_default));
                    self.add_radio_pair(x0, &y, pane_w, row_h, gap, scale, .engine_primary, locale.tr(.fast_dxgi), !cfg.capture_gdi, .engine_gdi, locale.tr(.low_memory_gdi), cfg.capture_gdi);
                }
            },
            2 => {
                // PG_PIN
                self.add_check(x0, &y, pane_w, row_h, gap, .pin_top, locale.tr(.keep_pinned_windows_always_on), cfg.pin_always_on_top);
                self.add_check(x0, &y, pane_w, row_h, gap, .pin_text, locale.tr(.allow_pinning_plain_clipboard_text), cfg.pin_text_enabled);
            },
            3 => {
                // PG_RECORD
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.recording_folder));
                self.add_radio(x0, &y, pane_w, row_h, gap, .rec_follow, locale.tr(.follow_screenshot_save_folder), cfg.rec_follow_save_dir);
                self.add_text(x0, &y, pane_w, scale, cfg.output_dir(false));
                self.add_radio(x0, &y, pane_w, row_h, gap, .rec_custom, locale.tr(.use_custom_folder), !cfg.rec_follow_save_dir);

                if (!cfg.rec_follow_save_dir) self.add_path(x0, &y, pane_w, row_h, gap, scale, .choose_rec_dir, cfg.output_dir(true), locale);
                y += dip(scale, 8);
                self.add_combo(x0, &y, split, field_w, row_h, gap, .rec_format, locale.tr(.recording_format), if (self.include_permissions_page) fmt_opts[0..2] else &fmt_opts, @intCast(@backingInt(cfg.rec_format)));
                self.add_combo(x0, &y, split, field_w, row_h, gap, .rec_fps, locale.tr(.frame_rate), if (cfg.rec_format == .gif) fps_opts[0 .. fps_opts.len - 1] else &fps_opts, cfg.frame_rate_index());
                if (cfg.rec_format != .gif) {
                    self.add_combo(x0, &y, split, field_w, row_h, gap, .rec_quality, locale.tr(.quality), self.options(locale, &.{ .ui_auto_other, .compact, .high, .custom_bitrate }), @intCast(@backingInt(cfg.rec_quality)));
                    if (cfg.rec_quality == .custom) {
                        if (!self.editing_rate) {
                            self.rate_len = (std.fmt.bufPrint(&self.rate_buf, "{d}", .{cfg.rec_kbps}) catch unreachable).len;
                        }
                        self.push(.{
                            .kind = .hotkey,
                            .id = .rec_rate,
                            .rect = .{ .left = x0 + split, .top = y, .right = x0 + split + field_w, .bottom = y + row_h },
                            .label = locale.tr(.bitrate_kbps),
                            .value_text = if (self.editing_rate and self.rate_len == 0) "100 - 200000" else self.rate_buf[0..self.rate_len],
                            .selected = self.editing_rate,
                        });
                        y += row_h + gap;
                    }
                }
                if (cfg.rec_format == .mp4) {
                    const audio = self.options(locale, &.{ .silent, .system_audio, .microphone, .system_and_microphone });
                    self.add_combo(x0, &y, split, field_w, row_h, gap, .rec_audio, locale.tr(.audio), audio, @intCast(cfg.rec_audio));
                }
                self.add_check(x0, &y, pane_w, row_h, gap, .rec_border, locale.tr(.show_recording_area_border), cfg.rec_border);
                self.add_check(x0, &y, pane_w, row_h, gap, .rec_cursor, locale.tr(.capture_mouse_cursor), cfg.rec_cursor);
                if (cfg.rec_cursor and self.click_effects_available) self.add_check(x0, &y, pane_w, row_h, gap, .rec_click_fx, locale.tr(.highlight_mouse_clicks), cfg.rec_click_fx);
                y += dip(scale, 4);
                self.add_button(x0, &y, btn_w, row_h, gap, .rec_jump_keys, locale.tr(.set_recording_hotkey));
            },
            4 => {
                // PG_PICKER
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.copy_format), locale.tr(.click_to_copy_tab_toggles));
                self.add_radio_pair(x0, &y, pane_w, row_h, gap, scale, .pick_hex, "HEX   #3A4651", cfg.picker_hex_default, .pick_rgb, "RGB   58, 70, 81", !cfg.picker_hex_default);
                y += dip(scale, 6);
                self.add_check(x0, &y, pane_w, row_h, gap, .pick_live, locale.tr(.live_sampling_disable_over_remote), cfg.picker_live);
                y += dip(scale, 4);
                self.add_button(x0, &y, btn_w, row_h, gap, .pick_jump_keys, locale.tr(.set_color_picker_hotkey));
            },
            5 => {
                // PG_OCR
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.on_device_ocr_engine), locale.tr(.the_system_reads_text_and));
                self.add_text(x0, &y, pane_w, scale, switch (self.ocr_state) {
                    1, 4 => locale.tr(.ocr_ready),
                    2 => locale.tr(.ocr_downloading),
                    3 => locale.tr(.ocr_failure),
                    else => locale.tr(.ocr_missing),
                });
                y += dip(scale, 6);
                if (self.ocr_state == 1) {
                    self.add_button(x0, &y, btn_w, row_h, gap, .ocr_remove, locale.tr(.ocr_uninstall));
                } else if (self.ocr_state != 2 and self.ocr_state != 4) {
                    self.add_button(x0, &y, btn_w, row_h, gap, .ocr_install, locale.tr(.ocr_get));
                }
                y += dip(scale, 6);
                self.add_check(x0, &y, pane_w, row_h, gap, .ocr_enabled, locale.tr(.enable_ocr_recognition_and_quick), cfg.ocr_enabled);
                self.add_check(x0, &y, pane_w, row_h, gap, .ocr_table, locale.tr(.preserve_table_columns_automatically_tab), cfg.ocr_preserve_table);

                y += dip(scale, 12);
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.translate_section), locale.tr(.translate_hint));
                const preset_opts = comptime blk: {
                    var opts: [config.TRANSLATE_PRESETS.len][]const u8 = undefined;
                    for (config.TRANSLATE_PRESETS, 0..) |p, idx| opts[idx] = p.label;
                    break :blk opts;
                };
                self.add_combo(x0, &y, split, field_w, row_h, gap, .tr_preset, locale.tr(.translate_preset_label), &preset_opts, @intCast(std.math.clamp(cfg.translate_preset, 0, @as(i32, @intCast(preset_opts.len - 1)))));
                const lang_first = self.choice_count;
                self.choice_labels[self.choice_count] = locale.tr(.translate_lang_auto);
                self.choice_count += 1;
                const fixed_langs = [_][]const u8{ "简体中文", "English", "日本語", "한국어", "繁體中文" };
                for (fixed_langs) |fl| {
                    self.choice_labels[self.choice_count] = fl;
                    self.choice_count += 1;
                }
                const tr_lang_opts = self.choice_labels[lang_first..self.choice_count];
                self.add_combo(x0, &y, split, field_w, row_h, gap, .tr_lang, locale.tr(.translate_lang_label), tr_lang_opts, @intCast(std.math.clamp(cfg.translate_lang, 0, @as(i32, @intCast(tr_lang_opts.len - 1)))));

                const field_labels = [_]i18n.StringId{ .translate_url_label, .translate_model_label, .translate_key_label };
                for (field_labels, 0..) |lid, fi| {
                    self.push(.{
                        .kind = .text,
                        .rect = .{ .left = x0, .top = y, .right = x0 + split - gap, .bottom = y + row_h },
                        .label = locale.tr(lid),
                    });
                    self.tr_rects[fi] = .{ .left = x0 + split, .top = y, .right = x0 + split + field_w, .bottom = y + row_h };
                    y += row_h + gap;
                }
                y += dip(scale, 4);
                self.add_button_pair(x0, &y, pane_w, row_h, gap, scale, .tr_apply, locale.tr(.translate_save), .tr_test, locale.tr(.translate_test));
            },
            6 => {
                // PG_HOTKEYS
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.global_hotkeys), locale.tr(.click_to_record_esc_or));
                const hk_labels: [config.HOTKEY_COUNT]i18n.StringId = .{ .page_capture, .capture_and_copy, .save_full_screen, .pin_clipboard, .toggle_pins, .color_picker, .record_screen, .ocr_text, .ocr_copy, .long_screenshot, .save_active_window, .translate_screenshot };
                for (0..config.HOTKEY_COUNT + config.EDITOR_COUNT) |row| {
                    // Preserve the 1.x display order without changing persisted slot numbers.
                    const i = switch (row) {
                        9 => 10,
                        10 => 9,
                        else => row,
                    };
                    const global = i < config.HOTKEY_COUNT;
                    if (i == config.HOTKEY_COUNT) {
                        y += dip(scale, 10);
                        self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.in_capture_shortcuts), locale.tr(.can_match_global_hotkeys_esc));
                    }
                    const index = i -| config.HOTKEY_COUNT;
                    const label = if (global)
                        locale.tr(hk_labels[i])
                    else
                        locale.editor_name(@fromBackingInt(@intCast(index + 1)));
                    const shortcut = if (global)
                        cfg.hotkey_slice(i)
                    else
                        cfg.editor_label(@fromBackingInt(@intCast(index + 1)), &self.editor_labels[index]);
                    const selected = self.recording_hk_slot == @as(i32, @intCast(i));
                    const val = if (selected)
                        (if (self.hotkey_conflict) locale.tr(.already_in_use) else if (self.hotkey_reserved) locale.tr(.choose_another_shortcut) else locale.tr(.press_key_esc_clears))
                    else if (shortcut.len == 0 or std.mem.eql(u8, shortcut, "None"))
                        locale.tr(.none)
                    else
                        shortcut;
                    self.push(.{
                        .kind = .hotkey,
                        .id = @fromBackingInt(@intCast(@backingInt(WidgetId.hk_slot_0) + i)),
                        .rect = .{ .left = x0 + split, .top = y, .right = x0 + split + @min(dip(scale, 220), field_w), .bottom = y + row_h },
                        .label = label,
                        .value_text = val,
                        .enabled = !global or self.unavailable_hotkeys & (@as(u32, 1) << @intCast(i)) == 0,
                        .selected = selected,
                    });
                    y += row_h + gap;
                }
                y += dip(scale, 8);
                if (!self.include_permissions_page) self.add_check(x0, &y, pane_w, row_h, gap, .hk_fullscreen, locale.tr(.yield_global_hotkeys_while_a), cfg.yield_hotkey_fullscreen);
                self.add_heading_help(platform, x0, &y, pane_w, scale, locale.tr(.yield_apps), locale.tr(.yield_apps_hint));
                const apply_w = dip(scale, 110);
                self.apps_rect = .{ .left = x0, .top = y, .right = x0 + pane_w - apply_w - gap, .bottom = y + row_h };
                self.add_button(x0 + pane_w - apply_w, &y, apply_w, row_h, gap, .apps_apply, locale.tr(.apply));
                y += dip(scale, 10);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.p_gestures));
                const gestures = [_]struct { i18n.StringId, []const u8 }{
                    .{ .sc_window, locale.tr(.k_click) },
                    .{ .copy, if (cfg.auto_copy_on_double_click) locale.tr(.k_enter_dbl) else "Enter" },
                    .{ .sc_toolbar_focus, "Tab / Shift+Tab" },
                    .{ .sc_toolbar_activate, locale.tr(.k_enter_space) },
                    .{ .sc_cancel, "Esc" },
                    .{ .sc_pin_edit, locale.tr(.k_space) },
                    .{ .sc_zoom, locale.tr(.k_wheel) },
                    .{ .sc_opacity, locale.tr(.k_ctrl_wheel) },
                    .{ .sc_close, locale.tr(.k_dbl_esc) },
                    .{ .sc_grow, locale.tr(.k_wheel_cap) },
                    .{ .sc_nudge, locale.tr(.k_arrows) },
                    .{ .sc_nudge10, locale.tr(.k_shift_same) },
                };
                for (gestures) |gesture| {
                    var top = y;
                    self.add_text(x0, &top, split - gap, scale, locale.tr(gesture[0]));
                    self.add_text(x0 + split, &y, pane_w - split, scale, gesture[1]);
                }
                self.add_text(x0, &y, pane_w, scale, locale.tr(.shift_constrains_shapes_scroll_to));
            },
            7 => {
                // AppKit owns the permission controls and their live status.
                self.permission_rect = .{
                    .left = x0,
                    .top = y,
                    .right = width - pad,
                    .bottom = height - pad,
                };
            },
            8 => {
                // PG_UPDATE
                self.add_heading_help(platform, x0, &y, pane_w, scale, std.fmt.bufPrint(&self.version_label, "{s}  {s}", .{ locale.tr(.current_version), config.product }) catch config.product, locale.tr(.only_checks_the_latest_version));
                self.add_button_pair(x0, &y, pane_w, row_h, gap, scale, .upd_check, locale.tr(.check_now), .upd_install, locale.tr(.update_now));
                self.widgets[self.widget_count - 2].enabled = !self.update.running();
                self.widgets[self.widget_count - 1].enabled = self.update.ready();
                self.add_text(x0, &y, pane_w, scale, self.update.description(locale));
                self.add_check(x0, &y, pane_w, row_h, gap, .upd_auto, std.mem.span(i18n.text(locale.language, .pref_auto_update)), cfg.auto_update);
                switch (self.update.status) {
                    .network_error, .invalid, .install_error => self.add_button(x0, &y, btn_w, row_h, gap, .upd_manual, locale.tr(.download_manually)),
                    else => {},
                }
            },
            9 => {
                // PG_ABOUT
                self.add_heading_help(platform, x0, &y, pane_w, scale, config.product, locale.tr(.louietang_cohenjikan_and_contributors));
                self.add_text(x0, &y, pane_w, scale, locale.tr(.a_lightweight_fast_screenshot_and));
                self.add_text(x0, &y, pane_w, scale, locale.tr(.license_mit));
                y += dip(scale, 10);
                self.add_button(x0, &y, btn_w, row_h, gap, .about_github, locale.tr(.open_github_repository));
            },
            10 => {
                // PG_TOOLBAR ("功能选择")
                self.add_text(x0, &y, pane_w, scale, locale.tr(.toolbar_hint));
                y += dip(scale, 8);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.toolbar_preview));
                const prev_h = dip(scale, 50);
                self.tb_preview_rect = .{ .left = x0, .top = y, .right = x0 + pane_w, .bottom = y + prev_h };
                y += prev_h + dip(scale, 14);
                self.add_heading(x0, &y, pane_w, scale, locale.tr(.toolbar_modules));

                const col_gap = dip(scale, 10);
                const row_gap = dip(scale, 8);
                const card_w = @max(dip(scale, 110), @divTrunc(pane_w - col_gap, 2));
                const card_h = dip(scale, 42);
                self.tb_grid = .{
                    .x = x0,
                    .top_content = y + self.scroll_y,
                    .card_w = card_w,
                    .card_h = card_h,
                    .col_gap = col_gap,
                    .row_gap = row_gap,
                    .pane_w = pane_w,
                };
                if (!self.tb_drag.initialized or self.tb_drag.layout_x != x0 or
                    self.tb_drag.layout_w != pane_w or self.tb_drag.layout_scale != scale)
                {
                    for (cfg.toolbar_order, 0..) |slot, pos| {
                        if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
                        self.tb_drag.anim_x[slot] = self.tb_grid.cell_x(pos);
                        self.tb_drag.anim_y[slot] = self.tb_grid.cell_y(pos);
                        self.tb_drag.vel_x[slot] = 0.0;
                        self.tb_drag.vel_y[slot] = 0.0;
                        self.tb_drag.lift[slot] = 0.0;
                        self.tb_drag.lift_v[slot] = 0.0;
                    }
                    self.tb_drag.initialized = true;
                    self.tb_drag.layout_x = x0;
                    self.tb_drag.layout_w = pane_w;
                    self.tb_drag.layout_scale = scale;
                }
                y += self.tb_grid.total_height() + dip(scale, 16);
                self.add_button_pair(x0, &y, pane_w, row_h, 0, scale, .tb_select_all, locale.tr(.toolbar_select_all), .restore_defaults, locale.tr(.restore_defaults));
            },
            else => {},
        }

        // Bottom "恢复默认 / Restore Defaults" button matching preferences_pages.inc line 370.
        if (self.active_page <= 6 or self.active_page == 8) {
            y += dip(scale, 16);
            self.add_button(x0, &y, btn_w, row_h, 0, .restore_defaults, locale.tr(.restore_defaults));
        }

        const content_bottom = y + self.scroll_y + pad;
        self.max_scroll = @max(0, content_bottom - height);
        const clipped = std.math.clamp(self.scroll_y, 0, self.max_scroll);
        if (clipped != self.scroll_y) {
            const delta = self.scroll_y - clipped;
            for (self.widgets[0..self.widget_count]) |*widget| {
                if (widget.in_rail) continue;
                widget.rect.top += delta;
                widget.rect.bottom += delta;
            }
            if (!self.apps_rect.is_empty()) {
                self.apps_rect.top += delta;
                self.apps_rect.bottom += delta;
            }
            if (!self.tb_preview_rect.is_empty()) {
                self.tb_preview_rect.top += delta;
                self.tb_preview_rect.bottom += delta;
            }
            for (&self.tr_rects) |*tr| {
                if (!tr.is_empty()) {
                    tr.top += delta;
                    tr.bottom += delta;
                }
            }
            self.scroll_y = clipped;
        }
    }

    fn add_heading(self: *PrefsUi, x: i32, y: *i32, w: i32, scale: f32, label: []const u8) void {
        const h = dip(scale, 24);
        self.push(.{ .kind = .heading, .rect = .{ .left = x, .top = y.*, .right = x + w, .bottom = y.* + h }, .label = label });
        y.* += h + dip(scale, 6);
    }

    fn measure_label_w(platform: *const types.Platform, font: *const types.Font, label: []const u8, scale: f32) i32 {
        if (platform.text_measure) |mfn| {
            return mfn(platform.context, font, label.ptr, label.len).width;
        }
        return dip(scale, @as(f32, @floatFromInt(label.len)) * 8.0);
    }

    fn add_heading_help(self: *PrefsUi, platform: *const types.Platform, x: i32, y: *i32, w: i32, scale: f32, label: []const u8, hint: []const u8) void {
        const h = dip(scale, 24);
        const font_head = types.Font{ .pixel_size = 14.0 * scale, .bold = true, .monospace = false };
        const lw = measure_label_w(platform, &font_head, label, scale);
        const side = dip(scale, 24);
        const hx = x + @min(lw + dip(scale, 6), w - side);
        self.push(.{ .kind = .heading, .rect = .{ .left = x, .top = y.*, .right = hx - dip(scale, 2), .bottom = y.* + h }, .label = label });
        self.push(.{
            .kind = .help,
            .rect = .{ .left = hx, .top = y.*, .right = hx + side, .bottom = y.* + side },
            .hint = hint,
            .glyph = .help,
        });
        y.* += h + dip(scale, 8);
    }

    fn add_text(self: *PrefsUi, x: i32, y: *i32, w: i32, scale: f32, label: []const u8) void {
        const h = dip(scale, 24);
        self.push(.{ .kind = .text, .rect = .{ .left = x, .top = y.*, .right = x + w, .bottom = y.* + h }, .label = label });
        y.* += h + dip(scale, 4);
    }

    fn add_check(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, id: WidgetId, label: []const u8, checked: bool) void {
        self.push(.{
            .kind = .checkbox,
            .id = id,
            .rect = .{ .left = x, .top = y.*, .right = x + w, .bottom = y.* + row_h },
            .label = label,
            .checked = checked,
        });
        y.* += row_h + gap;
    }

    fn add_check_help(self: *PrefsUi, platform: *const types.Platform, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, scale: f32, id: WidgetId, label: []const u8, checked: bool, hint: []const u8) void {
        const side = dip(scale, 24);
        const font_body = types.Font{ .pixel_size = 14.0 * scale, .bold = false, .monospace = false };
        const lw = measure_label_w(platform, &font_body, label, scale);
        const inset = dip(scale, 36);
        const cw = @min(lw + inset + dip(scale, 8), w - side - dip(scale, 4));
        self.push(.{
            .kind = .checkbox,
            .id = id,
            .rect = .{ .left = x, .top = y.*, .right = x + cw, .bottom = y.* + row_h },
            .label = label,
            .checked = checked,
        });
        const hx = x + cw + dip(scale, 2);
        self.push(.{
            .kind = .help,
            .rect = .{ .left = hx, .top = y.* + @divTrunc(row_h - side, 2), .right = hx + side, .bottom = y.* + @divTrunc(row_h + side, 2) },
            .hint = hint,
            .glyph = .help,
        });
        y.* += row_h + gap;
    }

    fn add_radio(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, id: WidgetId, label: []const u8, checked: bool) void {
        self.push(.{
            .kind = .radio,
            .id = id,
            .rect = .{ .left = x, .top = y.*, .right = x + w, .bottom = y.* + row_h },
            .label = label,
            .checked = checked,
        });
        y.* += row_h + gap;
    }

    fn add_radio_pair(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, scale: f32, id1: WidgetId, l1: []const u8, c1: bool, id2: WidgetId, l2: []const u8, c2: bool) void {
        const half = @min(@divTrunc(w - dip(scale, 12), 2), dip(scale, 196));
        self.push(.{
            .kind = .radio,
            .id = id1,
            .rect = .{ .left = x, .top = y.*, .right = x + half, .bottom = y.* + row_h },
            .label = l1,
            .checked = c1,
        });
        self.push(.{
            .kind = .radio,
            .id = id2,
            .rect = .{ .left = x + half + dip(scale, 12), .top = y.*, .right = x + half * 2 + dip(scale, 12), .bottom = y.* + row_h },
            .label = l2,
            .checked = c2,
        });
        y.* += row_h + gap;
    }

    // Widgets retain their choices through painting and input dispatch.
    fn options(self: *PrefsUi, locale: i18n.Locale, labels: []const i18n.StringId) []const []const u8 {
        const first = self.choice_count;
        for (labels) |id| {
            self.choice_labels[self.choice_count] = locale.tr(id);
            self.choice_count += 1;
        }
        return self.choice_labels[first..self.choice_count];
    }

    fn languages(self: *PrefsUi, locale: i18n.Locale) []const []const u8 {
        var names = std.mem.splitScalar(u8, locale.tr(.language_choices), '|');
        while (names.next()) |name| {
            self.choice_labels[self.choice_count] = name;
            self.choice_count += 1;
        }
        return self.choice_labels[0..self.choice_count];
    }

    fn add_combo(self: *PrefsUi, x: i32, y: *i32, split: i32, field_w: i32, row_h: i32, gap: i32, id: WidgetId, label: []const u8, choices: []const []const u8, cur: usize) void {
        const idx = if (choices.len > 0) @min(cur, choices.len - 1) else 0;
        self.push(.{
            .kind = .combo,
            .id = id,
            .rect = .{ .left = x + split, .top = y.*, .right = x + split + field_w, .bottom = y.* + row_h },
            .label = label,
            .value_text = if (choices.len > 0) choices[idx] else "",
            .choices = choices,
            .choice_idx = idx,
        });
        y.* += row_h + gap;
    }

    fn add_button(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, id: WidgetId, label: []const u8) void {
        self.push(.{
            .kind = .button,
            .id = id,
            .rect = .{ .left = x, .top = y.*, .right = x + w, .bottom = y.* + row_h },
            .label = label,
        });
        y.* += row_h + gap;
    }

    fn add_path(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, scale: f32, id: WidgetId, path: []const u8, locale: i18n.Locale) void {
        const bw = dip(scale, 84);
        var left = x;
        if (id == .choose_save_dir) {
            const label_w = dip(scale, 120);
            self.push(.{ .kind = .text, .rect = .{ .left = left, .top = y.*, .right = left + label_w, .bottom = y.* + row_h }, .label = locale.tr(.save_folder) });
            left += label_w;
        }
        self.push(.{ .kind = .text, .rect = .{ .left = left, .top = y.*, .right = x + w - bw - gap, .bottom = y.* + row_h }, .label = path });
        self.add_button(x + w - bw, y, bw, row_h, gap, id, locale.tr(.change));
    }

    fn add_button_pair(self: *PrefsUi, x: i32, y: *i32, w: i32, row_h: i32, gap: i32, scale: f32, id1: WidgetId, l1: []const u8, id2: WidgetId, l2: []const u8) void {
        const bw = @min(@divTrunc(w - dip(scale, 10), 2), dip(scale, 170));
        self.push(.{
            .kind = .button,
            .id = id1,
            .rect = .{ .left = x, .top = y.*, .right = x + bw, .bottom = y.* + row_h },
            .label = l1,
        });
        self.push(.{
            .kind = .button,
            .id = id2,
            .rect = .{ .left = x + bw + dip(scale, 10), .top = y.*, .right = x + bw * 2 + dip(scale, 10), .bottom = y.* + row_h },
            .label = l2,
        });
        y.* += row_h + gap;
    }

    // Start the exact 320ms expanding ink ripple centered at the click point.
    fn start_ripple(self: *PrefsUi, id: WidgetId, x: i32, y: i32, now_ms: f64) void {
        self.ripple = .{
            .active = true,
            .widget_id = id,
            .click_x = @floatFromInt(x),
            .click_y = @floatFromInt(y),
            .began_ms = now_ms,
        };
    }

    // Compute popup rectangle for an open combo dropdown.
    fn combo_popup_rect(self: *const PrefsUi, w: *const Widget) Rect {
        const item_h = dip(self.last_scale, 30);
        const total_h = item_h * @as(i32, @intCast(w.choices.len)) + dip(self.last_scale, 6);
        const top = if (w.rect.bottom + total_h <= self.last_height - 4)
            w.rect.bottom + dip(self.last_scale, 2)
        else
            @max(4, w.rect.top - total_h - dip(self.last_scale, 2));
        return .{ .left = w.rect.left, .top = top, .right = w.rect.right, .bottom = top + total_h };
    }

    // Hit testing and paint share one scrollbar geometry in physical pixels.
    fn scroll_thumb(self: *const PrefsUi) Rect {
        if (self.max_scroll <= 0) return .{};
        const margin = dip(self.last_scale, 8);
        const track_h = self.last_height - 2 * margin;
        const total = self.last_height + self.max_scroll;
        const h = @max(dip(self.last_scale, 32), @divTrunc(track_h * self.last_height, total));
        const top = margin + @divTrunc((track_h - h) * self.scroll_y, self.max_scroll);
        return .{ .left = self.last_width - dip(self.last_scale, 11), .top = top, .right = self.last_width - dip(self.last_scale, 5), .bottom = top + h };
    }

    fn widget_at(self: *const PrefsUi, x: i32, y: i32) ?usize {
        for (self.widgets[0..self.widget_count], 0..) |*w, i| {
            if (w.rect.contains(x, y)) return i;
        }
        return null;
    }

    fn tb_card_rect_screen(self: *const PrefsUi, slot: usize) Rect {
        const ax: i32 = @intFromFloat(@round(self.tb_drag.anim_x[slot]));
        const ay: i32 = @as(i32, @intFromFloat(@round(self.tb_drag.anim_y[slot]))) - self.scroll_y;
        return .{ .left = ax, .top = ay, .right = ax + self.tb_grid.card_w, .bottom = ay + self.tb_grid.card_h };
    }

    fn tb_hit_card(self: *const PrefsUi, x: i32, y: i32) ?u8 {
        if (self.active_page != 10 or !self.tb_drag.initialized) return null;
        for (0..config.TOOLBAR_SLOT_COUNT) |s| {
            if (self.tb_card_rect_screen(s).contains(x, y)) return @intCast(s);
        }
        return null;
    }

    fn tb_slot_pos(cfg: *const config.Config, slot: u8) ?usize {
        for (cfg.toolbar_order, 0..) |s, pos| {
            if (s == slot) return pos;
        }
        return null;
    }

    fn tb_update_drag_pos(self: *PrefsUi, cfg: *config.Config, x: i32, y: i32) void {
        if (self.tb_drag.dragging_slot < 0) return;
        const slot: usize = @intCast(self.tb_drag.dragging_slot);
        const fx: f32 = @floatFromInt(x);
        const fy: f32 = @floatFromInt(y);
        const scroll_f: f32 = @floatFromInt(self.scroll_y);

        const raw_x = fx - self.tb_drag.grab_dx;
        const raw_y = fy + scroll_f - self.tb_drag.grab_dy;

        const min_x: f32 = @floatFromInt(self.tb_grid.x);
        const max_x: f32 = @floatFromInt(self.tb_grid.x + self.tb_grid.pane_w - self.tb_grid.card_w);
        const min_y: f32 = @floatFromInt(self.tb_grid.top_content);
        const max_y: f32 = @floatFromInt(self.tb_grid.top_content + self.tb_grid.total_height() - self.tb_grid.card_h);

        const card_wf: f32 = @floatFromInt(@max(1, self.tb_grid.card_w));
        const card_hf: f32 = @floatFromInt(@max(1, self.tb_grid.card_h));

        const clamped_x = if (raw_x < min_x)
            min_x + rubberband(raw_x - min_x, card_wf * 0.8)
        else if (raw_x > max_x)
            max_x + rubberband(raw_x - max_x, card_wf * 0.8)
        else
            raw_x;
        const clamped_y = if (raw_y < min_y)
            min_y + rubberband(raw_y - min_y, card_hf * 1.4)
        else if (raw_y > max_y)
            max_y + rubberband(raw_y - max_y, card_hf * 1.4)
        else
            raw_y;

        self.tb_drag.anim_x[slot] = clamped_x;
        self.tb_drag.anim_y[slot] = clamped_y;

        const cx = clamped_x + card_wf * 0.5;
        const cy = clamped_y + card_hf * 0.5;
        const target_pos = self.tb_grid.pos_from_center(cx, cy);
        if (tb_slot_pos(cfg, @intCast(slot))) |cur_pos| {
            if (cur_pos != target_pos) {
                if (cfg.move_toolbar_slot(cur_pos, target_pos)) {
                    self.tb_drag.reordered = true;
                }
            }
        }
    }

    pub fn tb_is_animating(self: *const PrefsUi, cfg: *const config.Config) bool {
        if (self.active_page != 10 or !self.tb_drag.initialized) return false;
        if (self.tb_drag.dragging_slot >= 0) return true;
        for (cfg.toolbar_order, 0..) |slot, pos| {
            if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
            if (self.tb_drag.lift[slot] > 0.004 or @abs(self.tb_drag.lift_v[slot]) > 0.02) return true;
            if (@abs(self.tb_drag.anim_x[slot] - self.tb_grid.cell_x(pos)) > 0.15 or
                @abs(self.tb_drag.anim_y[slot] - self.tb_grid.cell_y(pos)) > 0.15 or
                @abs(self.tb_drag.vel_x[slot]) > 1.0 or @abs(self.tb_drag.vel_y[slot]) > 1.0)
            {
                return true;
            }
        }
        return false;
    }

    pub fn cursor_at(self: *const PrefsUi, x: i32, y: i32) types.Cursor {
        if (self.dragging_scroll or (self.max_scroll > 0 and x >= self.last_width - dip(self.last_scale, 17))) return .arrow;
        if (self.active_page == 10) {
            if (self.tb_drag.dragging_slot >= 0) return .move;
            if (self.tb_hit_card(x, y)) |slot| {
                const r = self.tb_card_rect_screen(slot);
                if (x >= r.right - dip(self.last_scale, 32)) return .move;
                return .hand;
            }
        }
        if (self.open_combo_id != .none) {
            for (self.widgets[0..self.widget_count]) |*w| {
                if (w.id == self.open_combo_id and self.combo_popup_rect(w).contains(x, y)) return .arrow;
            }
        }
        const w = &self.widgets[self.widget_at(x, y) orelse return .arrow];
        return switch (w.kind) {
            .help => .help,
            .hotkey => if (w.id == .rec_rate) .text else .hand,
            else => .arrow,
        };
    }

    // Handle pointer move, down, up, or scroll wheel; returns optional OS host action.
    pub fn on_mouse(
        self: *PrefsUi,
        cfg: *config.Config,
        kind: types.PointerKind,
        x: i32,
        y: i32,
        wheel_y: f32,
        now_ms: f64,
        out_config_changed: *bool,
    ) HostAction {
        out_config_changed.* = false;

        if (kind == .up) self.dragging_scroll = false;
        if (self.max_scroll > 0 and (self.dragging_scroll or (kind == .down and x >= self.last_width - dip(self.last_scale, 17)))) {
            const thumb = self.scroll_thumb();
            if (kind == .down) {
                self.blur();
                self.dragging_scroll = true;
                self.drag_offset = if (y >= thumb.top and y < thumb.bottom) y - thumb.top else @divTrunc(thumb.height(), 2);
            }
            const margin = dip(self.last_scale, 8);
            const travel = @max(1, self.last_height - 2 * margin - thumb.height());
            const offset = std.math.clamp(y - margin - self.drag_offset, 0, travel);
            self.scroll_y = @divTrunc(offset * self.max_scroll, travel);
            return .none;
        }
        if (kind == .wheel) {
            self.open_combo_id = .none;
            self.hovered_combo_row = -1;
            self.hovered_help_idx = -1;
            const delta: i32 = @intFromFloat(@round(-wheel_y * 24.0 * self.last_scale));
            self.scroll_y = @max(0, @min(self.scroll_y + delta, self.max_scroll));
            if (self.active_page == 10 and self.tb_drag.dragging_slot >= 0) {
                self.tb_update_drag_pos(cfg, @intFromFloat(@round(self.tb_drag.ptr_x)), @intFromFloat(@round(self.tb_drag.ptr_y)));
            }
            return .none;
        }

        // Apple-style interactive toolbar module grid on page 10 ("功能选择").
        if (self.active_page == 10 and self.tb_drag.initialized) {
            const fx: f32 = @floatFromInt(x);
            const fy: f32 = @floatFromInt(y);
            if (kind == .move) {
                self.tb_drag.ptr_x = fx;
                self.tb_drag.ptr_y = fy;
                if (self.tb_drag.pressed_slot >= 0) {
                    const dt_ms = now_ms - self.tb_drag.prev_ptr_ms;
                    if (dt_ms >= 2.0 and dt_ms <= 120.0) {
                        const dt_s: f32 = @floatCast(dt_ms / 1000.0);
                        const vx = std.math.clamp((fx - self.tb_drag.prev_ptr_x) / dt_s, -1800.0, 1800.0);
                        const vy = std.math.clamp((fy - self.tb_drag.prev_ptr_y) / dt_s, -1800.0, 1800.0);
                        self.tb_drag.ptr_vx = self.tb_drag.ptr_vx * 0.45 + vx * 0.55;
                        self.tb_drag.ptr_vy = self.tb_drag.ptr_vy * 0.45 + vy * 0.55;
                    }
                    self.tb_drag.prev_ptr_x = fx;
                    self.tb_drag.prev_ptr_y = fy;
                    self.tb_drag.prev_ptr_ms = now_ms;

                    if (self.tb_drag.dragging_slot < 0 and !self.tb_drag.pressed_on_check) {
                        const dx = fx - self.tb_drag.press_x;
                        const dy = fy - self.tb_drag.press_y;
                        const thresh = 5.0 * self.last_scale;
                        if (dx * dx + dy * dy >= thresh * thresh) {
                            self.tb_drag.dragging_slot = self.tb_drag.pressed_slot;
                            self.tb_drag.reordered = false;
                        }
                    }
                    if (self.tb_drag.dragging_slot >= 0) {
                        self.tb_update_drag_pos(cfg, x, y);
                        return .none;
                    }
                } else {
                    self.tb_drag.hovered_slot = -1;
                    self.tb_drag.hovered_on_check = false;
                    self.tb_drag.hovered_on_grip = false;
                    if (self.tb_hit_card(x, y)) |slot| {
                        const r = self.tb_card_rect_screen(slot);
                        self.tb_drag.hovered_slot = @intCast(slot);
                        self.tb_drag.hovered_on_check = (x < r.left + dip(self.last_scale, 38));
                        self.tb_drag.hovered_on_grip = (x >= r.right - dip(self.last_scale, 32));
                    }
                }
            } else if (kind == .up) {
                if (self.tb_drag.dragging_slot >= 0) {
                    const slot: usize = @intCast(self.tb_drag.dragging_slot);
                    // Apple velocity handoff (§5): pass release velocity to the landing spring.
                    self.tb_drag.vel_x[slot] = std.math.clamp(self.tb_drag.ptr_vx * 0.45, -900.0, 900.0);
                    self.tb_drag.vel_y[slot] = std.math.clamp(self.tb_drag.ptr_vy * 0.45, -900.0, 900.0);
                    if (self.tb_drag.reordered) out_config_changed.* = true;
                    self.tb_drag.dragging_slot = -1;
                    self.tb_drag.pressed_slot = -1;
                    self.tb_drag.reordered = false;
                    self.tb_drag.hovered_slot = if (self.tb_hit_card(x, y)) |hs| @intCast(hs) else -1;
                    return .none;
                }
                if (self.tb_drag.pressed_slot >= 0) {
                    const slot: u8 = @intCast(self.tb_drag.pressed_slot);
                    const r = self.tb_card_rect_screen(slot).inflate(dip(self.last_scale, 8));
                    if (r.contains(x, y)) {
                        if (cfg.toggle_toolbar_slot(slot)) out_config_changed.* = true;
                    }
                    self.tb_drag.pressed_slot = -1;
                    return .none;
                }
            } else if (kind == .down) {
                if (self.tb_hit_card(x, y)) |slot| {
                    const r = self.tb_card_rect_screen(slot);
                    self.hovered_help_idx = -1;
                    self.tb_drag.pressed_slot = @intCast(slot);
                    self.tb_drag.pressed_on_check = (x < r.left + dip(self.last_scale, 38));
                    self.tb_drag.pressed_on_grip = (x >= r.right - dip(self.last_scale, 32));
                    self.tb_drag.press_x = fx;
                    self.tb_drag.press_y = fy;
                    self.tb_drag.ptr_x = fx;
                    self.tb_drag.ptr_y = fy;
                    self.tb_drag.prev_ptr_x = fx;
                    self.tb_drag.prev_ptr_y = fy;
                    self.tb_drag.prev_ptr_ms = now_ms;
                    self.tb_drag.ptr_vx = 0.0;
                    self.tb_drag.ptr_vy = 0.0;
                    self.tb_drag.grab_dx = fx - self.tb_drag.anim_x[slot];
                    self.tb_drag.grab_dy = fy - (self.tb_drag.anim_y[slot] - @as(f32, @floatFromInt(self.scroll_y)));
                    self.tb_drag.reordered = false;
                    if (self.tb_drag.pressed_on_grip) {
                        // Instant lift on drag-handle press (§1 kill latency).
                        self.tb_drag.dragging_slot = @intCast(slot);
                        self.tb_drag.lift_v[slot] = 4.5;
                    }
                    return .none;
                }
            }
        }

        // If a dropdown popup is open, intercept hover/click inside it first.
        if (self.open_combo_id != .none) {
            for (self.widgets[0..self.widget_count]) |*w| {
                if (w.id != self.open_combo_id) continue;
                // The owner's second press closes the popup even in a cramped
                // viewport where the list and the field can overlap.
                if (kind == .down and w.rect.contains(x, y)) {
                    self.open_combo_id = .none;
                    self.hovered_combo_row = -1;
                    return .none;
                }
                const pop = self.combo_popup_rect(w);
                if (pop.contains(x, y)) {
                    const item_h = dip(self.last_scale, 30);
                    const row = @divFloor(y - pop.top - dip(self.last_scale, 3), item_h);
                    if (row < 0 or row >= @as(i32, @intCast(w.choices.len))) return .none;
                    if (kind == .move) {
                        self.hovered_combo_row = row;
                        return .none;
                    }
                    if (kind == .down) {
                        const chosen = w.id;
                        self.apply_combo_choice(cfg, chosen, @intCast(row));
                        self.open_combo_id = .none;
                        self.hovered_combo_row = -1;
                        out_config_changed.* = true;
                        return if (chosen == .tr_preset) .reset_translate else .none;
                    }
                } else {
                    self.hovered_combo_row = -1;
                    if (kind == .down) self.open_combo_id = .none;
                }
                break;
            }
        }

        if (kind == .move) {
            self.hovered_id = .none;
            self.hovered_help_idx = -1;
            if (self.widget_at(x, y)) |idx| {
                const w = &self.widgets[idx];
                if (w.kind == .help) self.hovered_help_idx = @intCast(idx) else self.hovered_id = w.id;
            }
            return .none;
        }

        if (kind != .down) return .none;
        self.recording_hk_slot = -1;
        self.hotkey_conflict = false;
        self.hotkey_reserved = false;
        if (self.editing_rate) self.commit_rate(cfg, out_config_changed);

        for (self.widgets[0..self.widget_count], 0..) |*w, idx| {
            if (!w.rect.contains(x, y)) continue;
            if (w.kind == .help) {
                self.hovered_help_idx = @intCast(idx);
                return .none;
            }
            if (w.id == .none or ((w.kind == .button or w.kind == .combo) and !w.enabled)) continue;
            self.hovered_help_idx = -1;

            // Keep feedback local to the clicked control.
            self.start_ripple(w.id, x, y, now_ms);

            switch (w.kind) {
                .nav => {
                    const page = @backingInt(w.id) - @backingInt(WidgetId.nav_general);
                    self.set_page(page);
                    return .none;
                },
                .combo => {
                    self.open_combo_id = w.id;
                    self.hovered_combo_row = -1;
                    return .none;
                },
                .hotkey => {
                    if (w.id == .rec_rate) {
                        self.editing_rate = true;
                        self.rate_len = 0;
                        return .none;
                    }
                    self.recording_hk_slot = @as(i32, @intCast(@backingInt(w.id) - @backingInt(WidgetId.hk_slot_0)));
                    return .none;
                },
                .checkbox, .radio => {
                    self.apply_toggle(cfg, w.id);
                    out_config_changed.* = true;
                    return .none;
                },
                .button => {
                    return self.apply_button(cfg, w.id, out_config_changed);
                },
                else => {},
            }
        }
        return .none;
    }

    // Handle normalized A-Z, 0-9 and function keys while editing a shortcut.
    pub fn on_key(self: *PrefsUi, cfg: *config.Config, key: u32, mods: u32, out_config_changed: *bool) bool {
        out_config_changed.* = false;
        if (self.editing_rate) {
            switch (key) {
                27 => self.editing_rate = false,
                13 => self.commit_rate(cfg, out_config_changed),
                8 => self.rate_len -|= 1,
                '0'...'9', 0x60...0x69 => {
                    if (self.rate_len < 6) {
                        self.rate_buf[self.rate_len] = @intCast('0' + (key & 15));
                        self.rate_len += 1;
                    }
                },
                else => return false,
            }
            return true;
        }
        if (self.recording_hk_slot >= 0) {
            if (key == 0) return false;
            const slot: usize = @intCast(self.recording_hk_slot);
            const hk = config.Hotkey{ .key = key, .modifiers = mods };
            self.hotkey_conflict = false;
            self.hotkey_reserved = false;
            if (slot >= config.HOTKEY_COUNT) {
                const index = slot - config.HOTKEY_COUNT;
                if (key == 27 or key == 8 or key == 46) {
                    cfg.editor_keys[index] = .{};
                } else {
                    const local = config.editor_key(key, mods) orelse {
                        if (key == 16 or key == 17 or key == 18 or key == 91 or key == 92) return false;
                        self.hotkey_reserved = true;
                        return true;
                    };
                    for (cfg.editor_keys, 0..) |binding, j| {
                        if (j != index and std.meta.eql(local, binding)) {
                            self.hotkey_conflict = true;
                            return true;
                        }
                    }
                    cfg.editor_keys[index] = local;
                }
                self.recording_hk_slot = -1;
                out_config_changed.* = true;
                return true;
            }
            var buf: [32]u8 = undefined;
            const text = if (key == 27 or key == 8 or key == 46) "None" else hk.label(&buf) orelse return false;
            if (!std.mem.eql(u8, text, "None")) {
                for (0..config.HOTKEY_COUNT) |i| {
                    if (i != slot and std.mem.eql(u8, cfg.hotkey_slice(i), text)) {
                        self.hotkey_conflict = true;
                        return true;
                    }
                }
            }
            cfg.set_hotkey(slot, text);
            self.recording_hk_slot = -1;
            self.hotkey_conflict = false;
            self.hotkey_reserved = false;
            out_config_changed.* = true;
            return true;
        }
        if (self.open_combo_id != .none) {
            if (key == 27) {
                self.open_combo_id = .none;
                self.hovered_combo_row = -1;
                return true;
            }
            for (self.widgets[0..self.widget_count]) |*w| {
                if (w.id != self.open_combo_id or w.choices.len == 0) continue;
                const row = if (self.hovered_combo_row < 0) @as(i32, @intCast(w.choice_idx)) else self.hovered_combo_row;
                const last: i32 = @intCast(w.choices.len - 1);
                switch (key) {
                    38 => self.hovered_combo_row = @max(0, row - 1),
                    40 => self.hovered_combo_row = @min(last, row + 1),
                    13 => {
                        self.apply_combo_choice(cfg, w.id, @intCast(@min(last, row)));
                        self.open_combo_id = .none;
                        self.hovered_combo_row = -1;
                        out_config_changed.* = true;
                    },
                    else => return false,
                }
                return true;
            }
        }
        return false;
    }

    pub fn commit_rate(self: *PrefsUi, cfg: *config.Config, changed: *bool) void {
        self.editing_rate = false;
        const n = std.fmt.parseInt(i32, self.rate_buf[0..self.rate_len], 10) catch return;
        if (n >= 100 and n <= 200000) {
            cfg.rec_kbps = n;
            changed.* = true;
        }
    }

    fn apply_toggle(self: *PrefsUi, cfg: *config.Config, id: WidgetId) void {
        _ = self;
        switch (id) {
            .show_tray => cfg.show_tray_icon = !cfg.show_tray_icon,
            .autostart => cfg.autostart = !cfg.autostart,
            .upd_auto => cfg.auto_update = !cfg.auto_update,
            .open_capture => cfg.open_capture_on_launch = !cfg.open_capture_on_launch,
            .also_save => cfg.also_save_on_copy = !cfg.also_save_on_copy,
            .app_name => cfg.app_name_prefix = !cfg.app_name_prefix,
            .rotate_sel => cfg.rotate_selection = !cfg.rotate_selection,
            .remember_tools => cfg.remember_tools = !cfg.remember_tools,
            .uniform_arrow => cfg.uniform_arrow = !cfg.uniform_arrow,
            .engine_primary => cfg.capture_gdi = false,
            .engine_gdi => cfg.capture_gdi = true,
            .pin_top => cfg.pin_always_on_top = !cfg.pin_always_on_top,
            .pin_text => cfg.pin_text_enabled = !cfg.pin_text_enabled,
            .rec_follow => cfg.rec_follow_save_dir = true,
            .rec_custom => cfg.rec_follow_save_dir = false,
            .rec_border => cfg.rec_border = !cfg.rec_border,
            .rec_cursor => cfg.rec_cursor = !cfg.rec_cursor,
            .rec_click_fx => cfg.rec_click_fx = !cfg.rec_click_fx,
            .pick_hex => cfg.picker_hex_default = true,
            .pick_rgb => cfg.picker_hex_default = false,
            .pick_live => cfg.picker_live = !cfg.picker_live,
            .ocr_enabled => cfg.ocr_enabled = !cfg.ocr_enabled,
            .ocr_table => cfg.ocr_preserve_table = !cfg.ocr_preserve_table,
            .hk_fullscreen => cfg.yield_hotkey_fullscreen = !cfg.yield_hotkey_fullscreen,
            else => {},
        }
    }

    fn apply_combo_choice(self: *PrefsUi, cfg: *config.Config, id: WidgetId, idx: usize) void {
        _ = self;
        switch (id) {
            .lang_combo => cfg.language = i18n.language(idx),
            .theme_combo => cfg.theme = @fromBackingInt(@intCast(@as(i32, @intCast(@min(idx, 2))))),
            .name_rule => cfg.file_name_rule = @intCast(@min(idx, 6)),
            .app_title => cfg.app_title_mode = @intCast(@min(idx, 1)),
            .hdr_output => cfg.hdr_output = idx == 1,
            .image_format => cfg.default_format = if (idx == 1) .jpeg else .png,
            .exit_ask => cfg.exit_ask = @fromBackingInt(@intCast(@as(i32, @intCast(@min(idx, 3))))),
            .detect_mode => cfg.detect_mode = @fromBackingInt(@intCast(@as(i32, @intCast(@min(idx, 2))))),
            .rec_format => cfg.rec_format = if (idx == 1) .gif else if (idx == 2) .wmv else .mp4,
            .rec_audio => cfg.rec_audio = @intCast(@min(idx, 3)),
            .rec_fps => cfg.rec_fps_index = @min(idx, config.RECORD_FPS.len - 1),
            .rec_quality => cfg.rec_quality = @fromBackingInt(@intCast(@as(i32, @intCast(@min(idx, 3))))),
            .tr_preset => cfg.apply_translate_preset(idx),
            .tr_lang => cfg.translate_lang = @intCast(@min(idx, 5)),
            else => {},
        }
    }

    fn apply_button(self: *PrefsUi, cfg: *config.Config, id: WidgetId, out_changed: *bool) HostAction {
        switch (id) {
            .choose_save_dir => return .choose_save_dir,
            .choose_rec_dir => return .choose_rec_dir,
            .choose_config_dir => return .choose_config_dir,
            .open_cfg_dir => return .open_config_dir,
            .open_cfg_ini => return .open_ini_file,
            .rec_jump_keys, .pick_jump_keys => {
                self.set_page(6);
                self.recording_hk_slot = if (id == .rec_jump_keys) @backingInt(config.HotkeySlot.record) else @backingInt(config.HotkeySlot.color_pick);
                return .none;
            },
            .upd_check => return .check_update,
            .upd_install => return .install_update,
            .ocr_install => return .install_ocr,
            .ocr_remove => return .remove_ocr,
            .upd_manual => return .manual_update,
            .about_github => return .open_github,
            .apps_apply => return .apply_apps,
            .tr_apply => return .apply_translate,
            .tr_test => return .test_translate,
            .tb_select_all => {
                cfg.select_all_toolbar_slots();
                out_changed.* = true;
                return .none;
            },
            .restore_defaults => {
                cfg.restore_page_defaults(self.active_page);
                out_changed.* = true;
                if (self.active_page == 5) return .reset_translate;
                if (self.active_page == 6) return .reset_apps;
                return .none;
            },
            else => return .none,
        }
    }

    // Render the entire Preferences window into a top-down BGRA buffer.
    // Returns true if a 320ms ink ripple is still animating and needs another frame.
    pub fn render(
        self: *PrefsUi,
        cfg: *const config.Config,
        platform: *const types.Platform,
        out_bgra: [*]u32,
        width: i32,
        height: i32,
        scale: f32,
        now_ms: f64,
    ) bool {
        return self.render_frame(cfg, platform, out_bgra, width, height, scale, now_ms, null);
    }

    // A timer tick can repaint only the animated widget on the previous frame.
    // All input, size and theme changes still request a complete layout.
    pub fn render_frame(
        self: *PrefsUi,
        cfg: *const config.Config,
        platform: *const types.Platform,
        out_bgra: [*]u32,
        width: i32,
        height: i32,
        scale: f32,
        now_ms: f64,
        pulse: ?*Rect,
    ) bool {
        if (width <= 0 or height <= 0) return false;
        const full = Rect{ .right = width, .bottom = height };
        const rail_w = @min(dip(scale, 146), @max(dip(scale, 84), @divTrunc(width, 4)));
        const tb_anim_before = self.tb_is_animating(cfg);
        var clip = full;
        if (pulse) |dirty| {
            if (tb_anim_before and self.last_width == width and self.last_height == height and self.last_scale == scale) {
                clip = .{ .left = rail_w, .top = 0, .right = width, .bottom = height };
            } else if (self.ripple.active and self.last_width == width and self.last_height == height and self.last_scale == scale) {
                for (self.widgets[0..self.widget_count]) |w| {
                    if (w.id == self.ripple.widget_id) {
                        clip = w.rect.intersect(full);
                        break;
                    }
                }
            }
            dirty.* = clip;
        }
        if (std.meta.eql(clip, full) or tb_anim_before) self.layout(cfg, platform, width, height, scale);

        const pal = PrefPalette.from_theme(cfg.is_dark());
        const surf = draw.Surface{ .pixels = out_bgra, .stride = width, .clip = clip };

        // 1. Fill left rail (#F4F5F4 / #1B1C1C) and right paper (#FFFFFF / #222323).
        draw.fill_rect(&surf, .{ .left = 0, .top = 0, .right = rail_w, .bottom = height }, pal.rail);
        draw.fill_rect(&surf, .{ .left = rail_w, .top = 0, .right = width, .bottom = height }, pal.paper);

        // Check active 320ms ink ripple progress.
        var ripple_still_running = false;
        var ripple_progress: f64 = 1.0;
        if (self.ripple.active) {
            const p = (now_ms - self.ripple.began_ms) / RIPPLE_MS;
            if (p >= 0.0 and p < 1.0) {
                ripple_progress = p;
                ripple_still_running = true;
            } else {
                self.ripple.active = false;
            }
        }

        const font_body = types.Font{ .pixel_size = 14.0 * scale, .bold = false, .monospace = false };
        const font_head = types.Font{ .pixel_size = 14.0 * scale, .bold = true, .monospace = false };
        const font_title = types.Font{ .pixel_size = 23.0 * scale, .bold = true, .monospace = false };
        const font_mono = types.Font{ .pixel_size = 13.0 * scale, .bold = false, .monospace = true };

        const pad = dip(scale, 26);
        const x0 = rail_w + pad;
        const pane_surf = draw.Surface{
            .pixels = out_bgra,
            .stride = width,
            .clip = clip.intersect(.{ .left = rail_w, .top = 0, .right = width, .bottom = height }),
        };

        // 2. Render all laid-out widgets (rail + right paper pane).
        if (!self.apps_rect.is_empty()) draw.fill_rounded_rect(&pane_surf, self.apps_rect, 5.0 * scale, pal.field, 255);
        for (self.tr_rects) |tr| {
            if (!tr.is_empty()) draw.fill_rounded_rect(&pane_surf, tr, 5.0 * scale, pal.field, 255);
        }
        for (self.widgets[0..self.widget_count], 0..) |*w, idx| {
            if (w.rect.intersect(clip).is_empty()) continue;
            const target = if (w.in_rail) &surf else &pane_surf;
            const is_hover = (w.id != .none and w.id == self.hovered_id);
            const has_ripple = (ripple_still_running and w.id != .none and w.id == self.ripple.widget_id);

            switch (w.kind) {
                .nav => {
                    var bg = pal.rail;
                    if (w.selected) {
                        bg = pal.selected;
                    } else if (is_hover) {
                        bg = glyphs.tone_rgb(pal.rail, pal.ink, 14);
                    }
                    const face = Rect{
                        .left = w.rect.left + dip(scale, 1),
                        .top = w.rect.top + dip(scale, 1),
                        .right = w.rect.right - dip(scale, 1),
                        .bottom = w.rect.bottom - dip(scale, 1),
                    };
                    if (bg != pal.rail) {
                        draw.fill_rounded_rect(target, face, 6.0 * scale, bg, 255);
                    }
                    if (has_ripple) {
                        self.paint_ripple(target, face, pal.ink, ripple_progress, scale);
                    }
                    // Exact alignment from preferences_style.inc: left=10, icon=19x19, text at left+27.
                    const icon_side = dip(scale, 19);
                    const ix = face.left + dip(scale, 10);
                    const iy = @divTrunc(face.top + face.bottom - icon_side, 2);
                    glyphs.draw_nav_glyph(target, w.glyph, .{ .left = ix, .top = iy, .right = ix + icon_side, .bottom = iy + icon_side }, pal.ink);
                    if (w.id == .nav_update and self.update.ready() and !w.selected) {
                        draw.draw_disc(target, @floatFromInt(face.right - dip(scale, 13)), @floatFromInt(@divTrunc(face.top + face.bottom, 2)), 3 * scale, pal.ink, 255);
                    }
                    draw_text_aligned(target, platform, if (w.selected) &font_head else &font_body, w.label, .{
                        .left = ix + dip(scale, 27),
                        .top = face.top,
                        .right = face.right - dip(scale, 6),
                        .bottom = face.bottom,
                    }, pal.ink, false);
                },
                .title => {
                    draw_text_aligned(target, platform, &font_title, w.label, w.rect, pal.ink, false);
                },
                .heading => {
                    draw_text_aligned(target, platform, &font_head, w.label, w.rect, pal.ink, false);
                },
                .text => {
                    draw_text_aligned(target, platform, &font_body, w.label, w.rect, pal.muted, false);
                },
                .checkbox, .radio => {
                    const face = Rect{
                        .left = w.rect.left + dip(scale, 1),
                        .top = w.rect.top + dip(scale, 1),
                        .right = w.rect.right - dip(scale, 1),
                        .bottom = w.rect.bottom - dip(scale, 1),
                    };
                    var bg = pal.paper;
                    if (is_hover) {
                        bg = glyphs.tone_rgb(pal.paper, pal.ink, 14);
                        draw.fill_rounded_rect(target, face, 6.0 * scale, bg, 255);
                    }
                    if (has_ripple) {
                        self.paint_ripple(target, face, pal.ink, ripple_progress, scale);
                    }
                    const side = dip(scale, 16);
                    const mx = face.left + dip(scale, 8);
                    const my = @divTrunc(face.top + face.bottom - side, 2);
                    glyphs.draw_selection_mark(target, .{ .left = mx, .top = my, .right = mx + side, .bottom = my + side }, w.kind == .radio, w.checked, pal.ink, pal.muted, bg);
                    draw_text_aligned(target, platform, &font_body, w.label, .{
                        .left = mx + side + dip(scale, 9),
                        .top = face.top,
                        .right = face.right - dip(scale, 4),
                        .bottom = face.bottom,
                    }, pal.ink, false);
                },
                .button => {
                    const face = Rect{
                        .left = w.rect.left + dip(scale, 1),
                        .top = w.rect.top + dip(scale, 1),
                        .right = w.rect.right - dip(scale, 1),
                        .bottom = w.rect.bottom - dip(scale, 1),
                    };
                    const bg = if (is_hover and w.enabled) glyphs.tone_rgb(pal.field, pal.ink, 14) else pal.field;
                    draw.fill_rounded_rect(target, face, 6.0 * scale, bg, 255);
                    if (has_ripple) {
                        self.paint_ripple(target, face, pal.ink, ripple_progress, scale);
                    }
                    draw_text_aligned(target, platform, &font_body, w.label, face, if (w.enabled) pal.ink else glyphs.tone_rgb(pal.paper, pal.ink, 92), true);
                },
                .combo => {
                    // Left label
                    draw_text_aligned(target, platform, &font_body, w.label, .{
                        .left = x0,
                        .top = w.rect.top,
                        .right = w.rect.left - dip(scale, 8),
                        .bottom = w.rect.bottom,
                    }, pal.ink, false);
                    // Right flat rounded dropdown face matching combo_face() in preferences_style.inc
                    const bg = if (w.enabled and (is_hover or self.open_combo_id == w.id)) glyphs.tone_rgb(pal.field, pal.ink, 14) else pal.field;
                    draw.fill_rounded_rect(target, w.rect, 5.0 * scale, bg, 255);
                    if (has_ripple) {
                        self.paint_ripple(target, w.rect, pal.ink, ripple_progress, scale);
                    }
                    draw_text_aligned(target, platform, &font_body, w.value_text, .{
                        .left = w.rect.left + dip(scale, 10),
                        .top = w.rect.top,
                        .right = w.rect.right - dip(scale, 24),
                        .bottom = w.rect.bottom,
                    }, if (w.enabled) pal.ink else pal.muted, false);
                    // Crisp chevron arrow
                    const cx: f32 = @floatFromInt(w.rect.right - dip(scale, 14));
                    const cy: f32 = @floatFromInt(@divTrunc(w.rect.top + w.rect.bottom, 2));
                    const d = @max(3.5 * scale, 3.0);
                    const chev = [_]f32{ cx - d, cy - d * 0.5, cx, cy + d * 0.5, cx + d, cy - d * 0.5 };
                    draw.draw_polyline(target, &chev, @max(1.2 * scale, 1.1), pal.ink, 255, false);
                },
                .hotkey => {
                    draw_text_aligned(target, platform, &font_body, w.label, .{
                        .left = x0,
                        .top = w.rect.top,
                        .right = w.rect.left - dip(scale, 8),
                        .bottom = w.rect.bottom,
                    }, pal.ink, false);
                    const bg = if (w.selected) pal.selected else if (is_hover) glyphs.tone_rgb(pal.field, pal.ink, 14) else pal.field;
                    draw.fill_rounded_rect(target, w.rect, 5.0 * scale, bg, 255);
                    if (has_ripple) {
                        self.paint_ripple(target, w.rect, pal.ink, ripple_progress, scale);
                    }
                    draw_text_aligned(target, platform, &font_mono, w.value_text, w.rect, if (w.enabled or w.selected) pal.ink else 0xDA4949, true);
                },
                .help => {
                    const hot = (self.hovered_help_idx == @as(i32, @intCast(idx)));
                    if (hot) {
                        draw.fill_rounded_rect(target, w.rect, @as(f32, @floatFromInt(w.rect.height())) * 0.5, pal.selected, 255);
                    }
                    const side = dip(scale, 19);
                    const gx = @divTrunc(w.rect.left + w.rect.right - side, 2);
                    const gy = @divTrunc(w.rect.top + w.rect.bottom - side, 2);
                    glyphs.draw_nav_glyph(target, .help, .{ .left = gx, .top = gy, .right = gx + side, .bottom = gy + side }, if (hot) pal.ink else pal.muted);
                },
            }
        }

        // 2b. Render Apple-style interactive "功能选择" preview bar & spring-animated draggable cards.
        var tb_still_animating = false;
        if (self.active_page == 10 and self.tb_drag.initialized) {
            tb_still_animating = self.step_and_render_toolbar_page(cfg, platform, &pane_surf, pal, scale, now_ms);
        }

        // Draw subtle scrollbar indicator if content overflows vertically.
        if (self.max_scroll > 0) {
            draw.fill_rounded_rect(&surf, self.scroll_thumb(), 3.0 * scale, glyphs.tone_rgb(pal.paper, pal.ink, if (self.dragging_scroll) 130 else 75), 255);
        }

        // 3. Draw active Combo popup menu on top of everything.
        if (self.open_combo_id != .none) {
            for (self.widgets[0..self.widget_count]) |*w| {
                if (w.id != self.open_combo_id) continue;
                const pop = self.combo_popup_rect(w);
                if (pop.intersect(clip).is_empty()) break;
                draw.fill_rounded_rect(&surf, pop, 6.0 * scale, pal.paper, 255);
                draw.draw_frame(&surf, pop, @max(dip(scale, 1), 1), glyphs.tone_rgb(pal.paper, pal.ink, 45), 255);
                const item_h = dip(scale, 30);
                for (w.choices, 0..) |choice, ci| {
                    const row_r = Rect{
                        .left = pop.left + dip(scale, 3),
                        .top = pop.top + dip(scale, 3) + @as(i32, @intCast(ci)) * item_h,
                        .right = pop.right - dip(scale, 3),
                        .bottom = pop.top + dip(scale, 3) + @as(i32, @intCast(ci + 1)) * item_h,
                    };
                    if (if (self.hovered_combo_row >= 0) self.hovered_combo_row == ci else ci == w.choice_idx) {
                        draw.fill_rounded_rect(&surf, row_r, 4.0 * scale, pal.selected, 255);
                    }
                    draw_text_aligned(&surf, platform, &font_body, choice, .{
                        .left = row_r.left + dip(scale, 8),
                        .top = row_r.top,
                        .right = row_r.right - dip(scale, 6),
                        .bottom = row_r.bottom,
                    }, pal.ink, false);
                }
                break;
            }
        }

        // 4. Draw floating help tooltip when hovering a '?' icon.
        if (self.hovered_help_idx >= 0 and self.hovered_help_idx < @as(i32, @intCast(self.widget_count))) {
            const hw = &self.widgets[@intCast(self.hovered_help_idx)];
            if (hw.hint.len > 0) {
                const tw = @min(measure_label_w(platform, &font_body, hw.hint, scale) + dip(scale, 22), width - rail_w - dip(scale, 24));
                const th = dip(scale, 34);
                const tx = @max(rail_w + dip(scale, 8), @min(hw.rect.left - tw + hw.rect.width(), width - tw - dip(scale, 10)));
                // Keep the hint clear of the native editor above the canvas.
                const below = hw.rect.bottom + dip(scale, 4);
                const over_edit = !self.apps_rect.is_empty() and below < self.apps_rect.bottom and below + th > self.apps_rect.top;
                const ty = if (below + th < height and !over_edit) below else @max(0, hw.rect.top - th - dip(scale, 4));
                const tip_r = Rect{ .left = tx, .top = ty, .right = tx + tw, .bottom = ty + th };
                draw.fill_rounded_rect(&surf, tip_r, 5.0 * scale, if (pal.is_dark) 0x343535 else 0x242625, 245);
                draw_text_aligned(&surf, platform, &font_body, hw.hint, .{
                    .left = tip_r.left + dip(scale, 10),
                    .top = tip_r.top,
                    .right = tip_r.right - dip(scale, 10),
                    .bottom = tip_r.bottom,
                }, 0xF5F5F5, false);
            }
        }

        return ripple_still_running or tb_still_animating;
    }

    fn step_and_render_toolbar_page(
        self: *PrefsUi,
        cfg: *const config.Config,
        platform: *const types.Platform,
        pane_surf: *const draw.Surface,
        pal: PrefPalette,
        scale: f32,
        now_ms: f64,
    ) bool {
        var dt: f32 = 0.016;
        if (self.tb_drag.last_frame_ms > 0.0 and now_ms > self.tb_drag.last_frame_ms) {
            dt = @floatCast(std.math.clamp((now_ms - self.tb_drag.last_frame_ms) / 1000.0, 0.002, 0.05));
        }
        self.tb_drag.last_frame_ms = now_ms;

        // Edge auto-scroll while dragging near viewport top/bottom.
        if (self.tb_drag.dragging_slot >= 0 and self.max_scroll > 0) {
            const edge = 40.0 * scale;
            const speed = 320.0 * scale * dt;
            if (self.tb_drag.ptr_y < edge and self.scroll_y > 0) {
                const factor = std.math.clamp((edge - self.tb_drag.ptr_y) / edge, 0.0, 1.0);
                self.scroll_y = @max(0, self.scroll_y - @as(i32, @intFromFloat(@ceil(speed * factor))));
            } else if (self.tb_drag.ptr_y > @as(f32, @floatFromInt(self.last_height)) - edge and self.scroll_y < self.max_scroll) {
                const factor = std.math.clamp((self.tb_drag.ptr_y - (@as(f32, @floatFromInt(self.last_height)) - edge)) / edge, 0.0, 1.0);
                self.scroll_y = @min(self.max_scroll, self.scroll_y + @as(i32, @intFromFloat(@ceil(speed * factor))));
            }
        }

        // Advance independent X, Y and lift springs for all 19 module cards.
        var animating = (self.tb_drag.dragging_slot >= 0);
        for (cfg.toolbar_order, 0..) |slot, pos| {
            if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
            const is_dragged = (self.tb_drag.dragging_slot == @as(i8, @intCast(slot)));
            if (is_dragged) {
                _ = step_spring(&self.tb_drag.lift[slot], &self.tb_drag.lift_v[slot], 1.0, 0.18, 1.0, dt);
            } else {
                const tx = self.tb_grid.cell_x(pos);
                const ty = self.tb_grid.cell_y(pos);
                const damp: f32 = if (self.tb_drag.lift[slot] > 0.05) 0.90 else 1.0;
                const mx = step_spring(&self.tb_drag.anim_x[slot], &self.tb_drag.vel_x[slot], tx, 0.28, damp, dt);
                const my = step_spring(&self.tb_drag.anim_y[slot], &self.tb_drag.vel_y[slot], ty, 0.28, damp, dt);
                const ml = step_spring(&self.tb_drag.lift[slot], &self.tb_drag.lift_v[slot], 0.0, 0.22, 1.0, dt);
                if (mx or my or ml) animating = true;
            }
        }

        // 1. Live screenshot toolbar preview capsule + active count badge.
        self.render_toolbar_preview(cfg, platform, pane_surf, pal, scale);

        // 2. Recessed ghost landing slot beneath the actively dragged card.
        if (self.tb_drag.dragging_slot >= 0) {
            const dslot: u8 = @intCast(self.tb_drag.dragging_slot);
            if (tb_slot_pos(cfg, dslot)) |tpos| {
                const ghost = self.tb_grid.cell_rect_screen(tpos, self.scroll_y);
                const rad = 10.0 * scale;
                const accent: u32 = if (pal.is_dark) 0x3B82F6 else 0x007AFF;
                const well_bg = glyphs.tone_rgb(pal.paper, accent, if (pal.is_dark) 30 else 18);
                const well_edge = glyphs.tone_rgb(pal.paper, accent, if (pal.is_dark) 120 else 95);
                draw.fill_rounded_rect(pane_surf, ghost, rad, well_bg, 255);
                glyphs.draw_rounded_outline(pane_surf, ghost, rad, @max(1.2 * scale, 1.0), well_edge, 195);
            }
        }

        const locale = i18n.Locale{ .language = cfg.active_language() };
        const font_card = types.Font{ .pixel_size = 13.5 * scale, .bold = false, .monospace = false };

        // 3. Draw resting cards first, then lifted/settling cards on top so shadows float cleanly.
        for (cfg.toolbar_order) |slot| {
            if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
            if (self.tb_drag.dragging_slot == @as(i8, @intCast(slot)) or self.tb_drag.lift[slot] >= 0.02) continue;
            self.render_toolbar_card(cfg, platform, pane_surf, pal, scale, locale, &font_card, slot, false);
        }
        for (cfg.toolbar_order) |slot| {
            if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
            if (self.tb_drag.dragging_slot == @as(i8, @intCast(slot))) continue;
            if (self.tb_drag.lift[slot] < 0.02) continue;
            self.render_toolbar_card(cfg, platform, pane_surf, pal, scale, locale, &font_card, slot, true);
        }
        if (self.tb_drag.dragging_slot >= 0) {
            self.render_toolbar_card(cfg, platform, pane_surf, pal, scale, locale, &font_card, @intCast(self.tb_drag.dragging_slot), true);
        }

        return animating;
    }

    fn render_toolbar_preview(
        self: *const PrefsUi,
        cfg: *const config.Config,
        platform: *const types.Platform,
        pane_surf: *const draw.Surface,
        pal: PrefPalette,
        scale: f32,
    ) void {
        const tray = self.tb_preview_rect;
        if (tray.is_empty()) return;

        // Right-aligned live enabled counter badge ("19 / 19") aligned with preview heading row.
        var count_buf: [24]u8 = undefined;
        const count_text = std.fmt.bufPrint(&count_buf, "{d} / {d}", .{ cfg.toolbar_enabled_count(), config.TOOLBAR_SLOT_COUNT }) catch "";
        if (count_text.len > 0) {
            const font_badge = types.Font{ .pixel_size = 12.5 * scale, .bold = false, .monospace = false };
            const bw = measure_label_w(platform, &font_badge, count_text, scale) + dip(scale, 14);
            const bh = dip(scale, 22);
            const br = Rect{
                .left = tray.right - bw,
                .top = tray.top - dip(scale, 29),
                .right = tray.right,
                .bottom = tray.top - dip(scale, 29) + bh,
            };
            draw.fill_rounded_rect(pane_surf, br, @as(f32, @floatFromInt(bh)) * 0.5, pal.field, 255);
            draw_text_aligned(pane_surf, platform, &font_badge, count_text, br, pal.muted, true);
        }

        // Recessed preview stage backdrop.
        const tray_rad = 10.0 * scale;
        const stage_bg: u32 = if (pal.is_dark) 0x1A1B1B else 0xF3F4F3;
        const stage_edge = glyphs.tone_rgb(stage_bg, pal.ink, if (pal.is_dark) 36 else 28);
        draw.fill_rounded_rect(pane_surf, tray, tray_rad, stage_bg, 255);
        glyphs.draw_rounded_outline(pane_surf, tray, tray_rad, @max(1.0 * scale, 1.0), stage_edge, 255);

        // Build visible slots in live order.
        var vis: [config.TOOLBAR_SLOT_COUNT]u8 = undefined;
        var vis_n: usize = 0;
        for (cfg.toolbar_order) |slot| {
            if (slot >= config.TOOLBAR_SLOT_COUNT) continue;
            if (!cfg.toolbar_enabled(slot)) continue;
            vis[vis_n] = slot;
            vis_n += 1;
        }
        if (vis_n == 0) return;

        var transitions: usize = 0;
        for (1..vis_n) |i| {
            if (toolbar.slot_category(vis[i]) != toolbar.slot_category(vis[i - 1])) transitions += 1;
        }
        const use_seps = transitions > 0 and transitions <= 4;
        const sep_n: i32 = if (use_seps) @intCast(transitions) else 0;

        // Fit the mini screenshot toolbar cleanly inside the preview stage.
        const max_bar_w = tray.width() - dip(scale, 20);
        const pad_x = dip(scale, 6);
        const sep_w = dip(scale, 7);
        const raw_bs = @divTrunc(@max(12, max_bar_w - 2 * pad_x - sep_n * sep_w), @as(i32, @intCast(vis_n)));
        const bs = std.math.clamp(raw_bs, dip(scale, 16), dip(scale, 26));
        const bar_w = 2 * pad_x + @as(i32, @intCast(vis_n)) * bs + sep_n * sep_w;
        const bar_h = bs + dip(scale, 8);
        const bx = @divTrunc(tray.left + tray.right - bar_w, 2);
        const by = @divTrunc(tray.top + tray.bottom - bar_h, 2);
        const bar_rect = Rect{ .left = bx, .top = by, .right = bx + bar_w, .bottom = by + bar_h };

        const tb_pal = if (pal.is_dark) &toolbar.PAL_DARK else &toolbar.PAL_LIGHT;
        glyphs.draw_soft_shadow(pane_surf, bar_rect, 6.0 * scale, 7.0 * scale, 2.0 * scale, if (pal.is_dark) 68 else 28);
        draw.fill_rounded_rect(pane_surf, bar_rect, 6.0 * scale, tb_pal.bg, 255);
        glyphs.draw_rounded_outline(pane_surf, bar_rect, 6.0 * scale, @max(1.0 * scale, 1.0), tb_pal.edge, 255);

        const active_slot: i8 = if (self.tb_drag.dragging_slot >= 0) self.tb_drag.dragging_slot else self.tb_drag.hovered_slot;
        const icon_sz: f32 = @as(f32, @floatFromInt(bs)) * 0.64;
        var cx = bx + pad_x;
        const cy = by + dip(scale, 4);
        for (0..vis_n) |i| {
            if (use_seps and i > 0 and toolbar.slot_category(vis[i]) != toolbar.slot_category(vis[i - 1])) {
                const sx = cx + @divTrunc(sep_w, 2);
                draw.fill_rect(pane_surf, .{ .left = sx, .top = cy + @divTrunc(bs, 5), .right = sx + 1, .bottom = cy + bs - @divTrunc(bs, 5) }, tb_pal.sep);
                cx += sep_w;
            }
            const slot = vis[i];
            const btn_r = Rect{ .left = cx, .top = cy, .right = cx + bs, .bottom = cy + bs };
            const is_hot = (active_slot == @as(i8, @intCast(slot)));
            if (is_hot) {
                draw.fill_rounded_rect(pane_surf, btn_r.inflate(-1), 4.0 * scale, tb_pal.sel_bg, 255);
            }
            const icon_kind = toolbar.slot_icon(slot, cfg.shape_tool, cfg.brush_tool, cfg.stroke_choice, cfg.uniform_arrow);
            const ink = if (slot == @backingInt(config.ToolbarSlot.ok)) tb_pal.ok_green else if (is_hot) tb_pal.accent_ink else tb_pal.ink;
            icons.draw_icon(
                pane_surf,
                icon_kind,
                (@as(f32, @floatFromInt(btn_r.left + btn_r.right)) - icon_sz) * 0.5,
                (@as(f32, @floatFromInt(btn_r.top + btn_r.bottom)) - icon_sz) * 0.5,
                icon_sz,
                ink,
                255,
            );
            cx += bs;
        }
    }

    fn render_toolbar_card(
        self: *const PrefsUi,
        cfg: *const config.Config,
        platform: *const types.Platform,
        pane_surf: *const draw.Surface,
        pal: PrefPalette,
        scale: f32,
        locale: i18n.Locale,
        font_card: *const types.Font,
        slot: u8,
        elevated_pass: bool,
    ) void {
        const lift = std.math.clamp(self.tb_drag.lift[slot], 0.0, 1.0);
        const is_dragged = (self.tb_drag.dragging_slot == @as(i8, @intCast(slot)));
        const is_pressed = (!is_dragged and self.tb_drag.pressed_slot == @as(i8, @intCast(slot)));
        const is_hover = (self.tb_drag.dragging_slot < 0 and self.tb_drag.hovered_slot == @as(i8, @intCast(slot)));
        const enabled = cfg.toolbar_enabled(slot);

        const base_r = self.tb_card_rect_screen(slot);
        // Subtle Apple physical scale: +3.2% when lifted, -1.2% on instant press down.
        const expand_f: f32 = if (lift > 0.005)
            lift * 0.032
        else if (is_pressed)
            -0.012
        else
            0.0;
        const dx: i32 = @intFromFloat(@round(@as(f32, @floatFromInt(base_r.width())) * expand_f * 0.5));
        const dy: i32 = @intFromFloat(@round(@as(f32, @floatFromInt(base_r.height())) * expand_f * 0.5));
        const card = Rect{
            .left = base_r.left - dx,
            .top = base_r.top - dy,
            .right = base_r.right + dx,
            .bottom = base_r.bottom + dy,
        };
        if (!elevated_pass and card.intersect(pane_surf.clip).is_empty()) return;

        const rad = 10.0 * scale;
        if (lift > 0.01) {
            const sh_spread = (6.0 + 10.0 * lift) * scale;
            const sh_oy = (2.0 + 5.0 * lift) * scale;
            const sh_alpha: u8 = @intFromFloat(@round((if (pal.is_dark) @as(f32, 118.0) else 52.0) * lift));
            glyphs.draw_soft_shadow(pane_surf, card, rad, sh_spread, sh_oy, sh_alpha);
        }

        // Apple-style layered card surfaces (elevated pure card vs calm resting tile).
        const rest_bg: u32 = if (pal.is_dark)
            (if (enabled) (if (is_hover) 0x313434 else 0x2A2C2C) else (if (is_hover) 0x2A2B2B else 0x242525))
        else
            (if (enabled) (if (is_hover) 0xEFF1F0 else 0xF7F8F7) else (if (is_hover) 0xF2F3F2 else 0xFAFAFA));
        const lift_bg: u32 = if (pal.is_dark) 0x353839 else 0xFFFFFF;
        const card_bg = if (lift > 0.01)
            glyphs.tone_rgb(rest_bg, lift_bg, @intFromFloat(@round(lift * 255.0)))
        else
            rest_bg;

        const rest_border: u32 = if (pal.is_dark)
            (if (enabled) 0x3A3D3D else 0x2F3131)
        else
            (if (enabled) 0xE1E3E1 else 0xEBECEB);
        const lift_border: u32 = if (pal.is_dark) 0x5B6062 else 0xCACCCA;
        const card_border = if (lift > 0.01)
            glyphs.tone_rgb(rest_border, lift_border, @intFromFloat(@round(lift * 255.0)))
        else
            rest_border;

        draw.fill_rounded_rect(pane_surf, card, rad, card_bg, 255);
        glyphs.draw_rounded_outline(pane_surf, card, rad, @max(1.0 * scale, 1.0), card_border, 255);

        // 1. 4x4 supersampled Checkbox mark.
        const chk_side = dip(scale, 16);
        const chk_x = card.left + dip(scale, 11);
        const chk_y = @divTrunc(card.top + card.bottom - chk_side, 2);
        const chk_accent: u32 = if (pal.is_dark) 0x58A6FF else 0x007AFF;
        const chk_fg = if (enabled) chk_accent else pal.muted;
        glyphs.draw_selection_mark(
            pane_surf,
            .{ .left = chk_x, .top = chk_y, .right = chk_x + chk_side, .bottom = chk_y + chk_side },
            false,
            enabled,
            chk_fg,
            pal.muted,
            if (enabled) 0xFFFFFF else card_bg,
        );

        // 2. Exact screenshot toolbar vector icon inside a soft Apple icon tile.
        const well_side = dip(scale, 26);
        const well_x = chk_x + chk_side + dip(scale, 10);
        const well_y = @divTrunc(card.top + card.bottom - well_side, 2);
        const well_r = Rect{ .left = well_x, .top = well_y, .right = well_x + well_side, .bottom = well_y + well_side };
        const well_bg: u32 = if (pal.is_dark)
            (if (enabled) 0x353839 else 0x292B2B)
        else
            (if (enabled) 0xFFFFFF else 0xF1F2F1);
        draw.fill_rounded_rect(pane_surf, well_r, 6.0 * scale, well_bg, 255);
        if (!pal.is_dark and enabled) {
            glyphs.draw_rounded_outline(pane_surf, well_r, 6.0 * scale, @max(0.9 * scale, 0.9), 0xE2E4E2, 255);
        }

        const icon_kind = toolbar.slot_icon(slot, cfg.shape_tool, cfg.brush_tool, cfg.stroke_choice, cfg.uniform_arrow);
        const icon_sz: f32 = 17.5 * scale;
        const tb_pal = if (pal.is_dark) &toolbar.PAL_DARK else &toolbar.PAL_LIGHT;
        const icon_ink = if (!enabled)
            glyphs.tone_rgb(card_bg, pal.ink, 95)
        else if (slot == @backingInt(config.ToolbarSlot.ok))
            tb_pal.ok_green
        else
            pal.ink;
        icons.draw_icon(
            pane_surf,
            icon_kind,
            (@as(f32, @floatFromInt(well_r.left + well_r.right)) - icon_sz) * 0.5,
            (@as(f32, @floatFromInt(well_r.top + well_r.bottom)) - icon_sz) * 0.5,
            icon_sz,
            icon_ink,
            255,
        );

        // 3. Module label.
        const text_ink = if (enabled) pal.ink else pal.muted;
        const grip_reserve = dip(scale, 28);
        draw_text_aligned(pane_surf, platform, font_card, toolbar_slot_label(locale, slot), .{
            .left = well_r.right + dip(scale, 9),
            .top = card.top,
            .right = @max(well_r.right + dip(scale, 12), card.right - grip_reserve),
            .bottom = card.bottom,
        }, text_ink, false);

        // 4. Apple-style 3-bar tactile reorder grip handle on the right edge.
        const gx0: f32 = @floatFromInt(card.right - dip(scale, 20));
        const gx1: f32 = @floatFromInt(card.right - dip(scale, 10));
        const gcy: f32 = @as(f32, @floatFromInt(card.top + card.bottom)) * 0.5;
        const gstep: f32 = 3.2 * scale;
        const gsw: f32 = @max(1.3 * scale, 1.15);
        const grip_hot = is_dragged or (is_hover and self.tb_drag.hovered_on_grip);
        const grip_ink = if (grip_hot) pal.ink else glyphs.tone_rgb(card_bg, pal.ink, if (is_hover) 118 else 72);
        draw.draw_line(pane_surf, gx0, gcy - gstep, gx1, gcy - gstep, gsw, grip_ink, 255);
        draw.draw_line(pane_surf, gx0, gcy, gx1, gcy, gsw, grip_ink, 255);
        draw.draw_line(pane_surf, gx0, gcy + gstep, gx1, gcy + gstep, gsw, grip_ink, 255);
    }

    // Paint the exact 320ms expanding clipped ink wave from preferences_style.inc ink_wave().
    fn paint_ripple(self: *const PrefsUi, surf: *const draw.Surface, box: Rect, ink_rgb: u32, progress: f64, scale: f32) void {
        const left = 1.0 - progress;
        const alpha: u8 = @intFromFloat(@round(42.0 * left));
        const dx_l = self.ripple.click_x - @as(f32, @floatFromInt(box.left));
        const dx_r = @as(f32, @floatFromInt(box.right)) - self.ripple.click_x;
        const dy_t = self.ripple.click_y - @as(f32, @floatFromInt(box.top));
        const dy_b = @as(f32, @floatFromInt(box.bottom)) - self.ripple.click_y;
        const dx = @max(dx_l, dx_r);
        const dy = @max(dy_t, dy_b);
        const max_r = @sqrt(dx * dx + dy * dy);
        const radius: f32 = 1.0 + max_r * @as(f32, @floatCast(1.0 - left * left));
        glyphs.draw_clipped_ripple(surf, box, dip(scale, 1), 6.0 * scale, self.ripple.click_x, self.ripple.click_y, radius, ink_rgb, alpha);
    }
};

// Rasterize UTF-8 label vertically centered (and optionally horizontally centered) inside box.
fn draw_text_aligned(
    surf: *const draw.Surface,
    platform: *const types.Platform,
    font: *const types.Font,
    text: []const u8,
    box: Rect,
    color_rgb: u32,
    center_x: bool,
) void {
    if (text.len == 0 or box.intersect(surf.clip).is_empty()) return;
    const measure_fn = platform.text_measure orelse return;
    const rast_fn = platform.text_rasterize orelse return;

    var label = text;
    var sz = measure_fn(platform.context, font, label.ptr, label.len);
    // Keep the filename and its nearest directories visible on long paths.
    var compact: [1028]u8 = undefined;
    if (sz.width > box.width() and text.len <= 1024 and (text[0] == '/' or text[0] == '\\' or (text.len > 1 and text[1] == ':'))) {
        const dots = "…";
        @memcpy(compact[0..dots.len], dots);
        var lo: usize = 0;
        var hi = text.len;
        const room = box.width() - measure_fn(platform.context, font, dots, dots.len).width;
        while (lo < hi) {
            var mid = (lo + hi) / 2;
            while (mid > lo and text[mid] & 0xc0 == 0x80) mid -= 1;
            if (measure_fn(platform.context, font, text[mid..].ptr, text.len - mid).width <= room) {
                hi = mid;
            } else {
                lo = mid + 1;
                while (lo < hi and text[lo] & 0xc0 == 0x80) lo += 1;
            }
        }
        @memcpy(compact[dots.len..][0 .. text.len - lo], text[lo..]);
        label = compact[0 .. dots.len + text.len - lo];
        sz = measure_fn(platform.context, font, label.ptr, label.len);
    }
    const max_w = @min(sz.width, @max(box.width(), 1));
    const max_h = @min(sz.height, @max(box.height(), 1));
    if (max_w <= 0 or max_h <= 0) return;

    var alpha_buf: [64 * 1024]u8 = undefined;
    const needed: usize = @intCast(max_w * max_h);
    if (needed > alpha_buf.len) return;
    @memset(alpha_buf[0..needed], 0);
    rast_fn(platform.context, font, label.ptr, label.len, &alpha_buf, max_w, max_h, max_w);

    const tx = if (center_x) @divTrunc(box.left + box.right - max_w, 2) else box.left;
    const ty = @divTrunc(box.top + box.bottom - max_h, 2);
    draw.draw_alpha_mask(surf, tx, ty, &alpha_buf, max_w, max_h, max_w, color_rgb, 255);
}
