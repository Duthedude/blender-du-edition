/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edscr
 */

#include "ED_screen.hh"
#include "ED_screen_types.hh"

#include "GPU_batch_presets.hh"
#include "GPU_immediate.hh"
#include "GPU_platform.hh"
#include "GPU_state.hh"

#include "BKE_global.hh"
#include "BKE_screen.hh"

#include "BLF_api.hh"

#include "BLI_listbase.hh"
#include "BLI_math_color_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_time.hh"

#include "BLT_translation.hh"

#include "WM_api.hh"

#include "UI_interface.hh"
#include "UI_resources.hh"

#include "screen_intern.hh"

namespace blender {

#define CORNER_RESOLUTION 3

static void do_vert_pair(gpu::VertBuf *vbo, uint pos, uint *vidx, int corner, int i)
{
  float inter[2];
  inter[0] = cosf(corner * M_PI_2 + (i * M_PI_2 / (CORNER_RESOLUTION - 1.0f)));
  inter[1] = sinf(corner * M_PI_2 + (i * M_PI_2 / (CORNER_RESOLUTION - 1.0f)));

  /* Snap point to edge */
  float div = 1.0f / max_ff(fabsf(inter[0]), fabsf(inter[1]));
  float exter[2];
  mul_v2_v2fl(exter, inter, div);
  exter[0] = roundf(exter[0]);
  exter[1] = roundf(exter[1]);

  if (i == 0 || i == (CORNER_RESOLUTION - 1)) {
    copy_v2_v2(inter, exter);
  }

  /* Small offset to be able to tell inner and outer vertex apart inside the shader.
   * Edge width is specified in the shader. */
  mul_v2_fl(inter, 1.0f - 0.0001f);
  mul_v2_fl(exter, 1.0f);

  GPU_vertbuf_attr_set(vbo, pos, (*vidx)++, inter);
  GPU_vertbuf_attr_set(vbo, pos, (*vidx)++, exter);
}

static gpu::Batch *batch_screen_edges_get(int *corner_len)
{
  static gpu::Batch *screen_edges_batch = nullptr;

  if (screen_edges_batch == nullptr) {
    GPUVertFormat format = {0};
    uint pos = GPU_vertformat_attr_add(&format, "pos", gpu::VertAttrType::SFLOAT_32_32);

    gpu::VertBuf *vbo = GPU_vertbuf_create_with_format(format);
    GPU_vertbuf_data_alloc(*vbo, CORNER_RESOLUTION * 2 * 4 + 2);

    uint vidx = 0;
    for (int corner = 0; corner < 4; corner++) {
      for (int c = 0; c < CORNER_RESOLUTION; c++) {
        do_vert_pair(vbo, pos, &vidx, corner, c);
      }
    }
    /* close the loop */
    do_vert_pair(vbo, pos, &vidx, 0, 0);

    screen_edges_batch = GPU_batch_create_ex(GPU_PRIM_TRI_STRIP, vbo, nullptr, GPU_BATCH_OWNS_VBO);
    gpu_batch_presets_register(screen_edges_batch);
  }

  if (corner_len) {
    *corner_len = CORNER_RESOLUTION * 2;
  }
  return screen_edges_batch;
}

#undef CORNER_RESOLUTION

/**
 * \brief Screen edges drawing.
 */
static void drawscredge_area(const ScrArea &area, float edge_thickness)
{
  rctf rect;
  BLI_rctf_rcti_copy(&rect, &area.totrct);
  BLI_rctf_pad(&rect, edge_thickness, edge_thickness);

  gpu::Batch *batch = batch_screen_edges_get(nullptr);
  GPU_batch_program_set_builtin(batch, GPU_SHADER_2D_AREA_BORDERS);
  GPU_batch_uniform_4fv(batch, "rect", (float *)&rect);
  GPU_batch_draw(batch);
}

void ED_screen_draw_edges(wmWindow *win)
{
  bScreen *screen = WM_window_get_active_screen(win);
  screen->do_draw = false;

  ARegion *region = screen->active_region;
  ScrArea *active_area = nullptr;

  if (region) {
    /* Find active area from active region. */
    const int pos[2] = {BLI_rcti_cent_x(&region->winrct), BLI_rcti_cent_y(&region->winrct)};
    active_area = BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, pos);
  }

  if (!active_area && win->runtime && win->runtime->eventstate) {
    for (ScrArea &area : screen->areabase) {
      if (BLI_rcti_isect_pt_v(&area.totrct, win->runtime->eventstate->xy)) {
        active_area = &area;
        break;
      }
      AZone *zone = ED_area_actionzone_find_xy(&area, win->runtime->eventstate->xy);
      /* Get area from action zone, if not scroll-bar. */
      if (zone && zone->type != AZONE_REGION_SCROLL) {
        active_area = &area;
        break;
      }
    }
  }

  /* Draw Unity-style panel tab strips in normal, maximized, and floating OS windows. */
  if (U.window_management_mode == USER_WM_UNITY) {
    screen_draw_unity_tabbars(win, active_area);
  }

  if (screen->state != SCREENNORMAL) {
    return;
  }

  if (screen->areabase.is_single() && win->global_areas.areabase.first_ == nullptr) {
    /* Do not show edges on windows without global areas and with only one editor. */
    return;
  }

  if (G.moving & G_TRANSFORM_WM) {
    active_area = BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, win->runtime->eventstate->xy);
    /* We don't want an active area when resizing, otherwise outline for active area flickers, see:
     * #136314. */
    if (active_area && !win->runtime->drawcalls.is_empty()) {
      active_area = nullptr;
    }
  }

  rcti scissor_rect;
  BLI_rcti_init_minmax(&scissor_rect);
  for (ScrArea &area : screen->areabase) {
    BLI_rcti_do_minmax_v(&scissor_rect, int2{area.v1->vec.x, area.v1->vec.y});
    BLI_rcti_do_minmax_v(&scissor_rect, int2{area.v3->vec.x, area.v3->vec.y});
  }

  if (GPU_type_matches_ex(GPU_DEVICE_INTEL_UHD, GPU_OS_UNIX, GPU_DRIVER_ANY, GPU_BACKEND_OPENGL)) {
    /* For some reason, on linux + Intel UHD Graphics 620 the driver
     * hangs if we don't flush before this. (See #57455) */
    GPU_flush();
  }

  GPU_scissor(scissor_rect.xmin,
              scissor_rect.ymin,
              BLI_rcti_size_x(&scissor_rect) + 1,
              BLI_rcti_size_y(&scissor_rect) + 1);
  GPU_scissor_test(true);

  float col[4];
  ui::theme::get_color_4fv(TH_EDITOR_BORDER, col);

  const float edge_thickness = float(U.border_width) * UI_SCALE_FAC;

  /* Entire width of the evaluated outline as far as the shader is concerned. */
  const float shader_scale = edge_thickness + EDITORRADIUS;
  const float corner_coverage[10] = {
      0.144f, 0.25f, 0.334f, 0.40f, 0.455, 0.5, 0.538, 0.571, 0.6, 0.625f};
  const float shader_width = corner_coverage[U.border_width - 1];

  GPU_blend(GPU_BLEND_ALPHA);

  int verts_per_corner = 0;
  gpu::Batch *batch = batch_screen_edges_get(&verts_per_corner);

  GPU_batch_program_set_builtin(batch, GPU_SHADER_2D_AREA_BORDERS);
  GPU_batch_uniform_1i(batch, "cornerLen", verts_per_corner);
  GPU_batch_uniform_1f(batch, "scale", shader_scale);
  GPU_batch_uniform_1f(batch, "width", shader_width);
  GPU_batch_uniform_4fv(batch, "color", col);

  for (ScrArea &area : screen->areabase) {
    drawscredge_area(area, edge_thickness);
  }

  float outline1[4];
  float outline2[4];
  rctf bounds;
  /* Outset by 1/2 pixel, regardless of UI scale or pixel size. #141550. */
  const float padding = 0.5f;
  ui::theme::get_color_4fv(TH_EDITOR_OUTLINE, outline1);
  ui::theme::get_color_4fv(TH_EDITOR_OUTLINE_ACTIVE, outline2);
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  for (ScrArea &area : screen->areabase) {
    BLI_rctf_rcti_copy(&bounds, &area.totrct);
    BLI_rctf_pad(&bounds, padding, padding);
    ui::draw_roundbox_4fv_ex(&bounds,
                             nullptr,
                             nullptr,
                             1.0f,
                             (&area == active_area) ? outline2 : outline1,
                             U.pixelsize,
                             EDITORRADIUS);
  }

  GPU_blend(GPU_BLEND_NONE);
  GPU_scissor_test(false);
}

void screen_draw_move_highlight(const wmWindow *win,
                                bScreen *screen,
                                eScreenAxis dir_axis,
                                float anim_factor)
{
  rctf rect = {SHRT_MAX, SHRT_MIN, SHRT_MAX, SHRT_MIN};

  for (const ScrEdge &edge : screen->edgebase) {
    if (edge.v1->editflag && edge.v2->editflag) {
      if (dir_axis == SCREEN_AXIS_H) {
        rect.xmin = std::min({rect.xmin, float(edge.v1->vec.x), float(edge.v2->vec.x)});
        rect.xmax = std::max({rect.xmax, float(edge.v1->vec.x), float(edge.v2->vec.x)});
        rect.ymin = rect.ymax = float(edge.v1->vec.y);
      }
      else {
        rect.ymin = std::min({rect.ymin, float(edge.v1->vec.y), float(edge.v2->vec.y)});
        rect.ymax = std::max({rect.ymax, float(edge.v1->vec.y), float(edge.v2->vec.y)});
        rect.xmin = rect.xmax = float(edge.v1->vec.x);
      }
    };
  }

  rcti window_rect;
  WM_window_screen_rect_calc(win, &window_rect);
  const float offset = U.border_width * UI_SCALE_FAC;
  const float width = std::min(2.0f * offset, 5.0f * UI_SCALE_FAC);
  if (dir_axis == SCREEN_AXIS_H) {
    BLI_rctf_pad(&rect, -offset, width);
  }
  else {
    BLI_rctf_pad(&rect, width, -offset);
  }

  float inner[4] = {1.0f, 1.0f, 1.0f, 0.4f * anim_factor};
  float outline[4];
  ui::theme::get_color_4fv(TH_EDITOR_BORDER, outline);
  outline[3] *= anim_factor;

  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(
      &rect, inner, nullptr, 1.0f, outline, width - U.pixelsize, 2.5f * UI_SCALE_FAC);
}

void screen_draw_region_scale_highlight(ARegion *region)
{
  rctf rect;
  BLI_rctf_rcti_copy(&rect, &region->winrct);
  ui::draw_roundbox_corner_set(ui::CNR_ALL);

  switch (region->alignment) {
    case RGN_ALIGN_RIGHT:
      rect.xmax = rect.xmin - U.pixelsize;
      rect.xmin = rect.xmax - (4.0f * U.pixelsize);
      rect.ymax -= EDITORRADIUS;
      rect.ymin += EDITORRADIUS;
      break;
    case RGN_ALIGN_LEFT:
      rect.xmin = rect.xmax + U.pixelsize;
      rect.xmax = rect.xmin + (4.0f * U.pixelsize);
      rect.ymax -= EDITORRADIUS;
      rect.ymin += EDITORRADIUS;
      break;
    case RGN_ALIGN_TOP:
      rect.ymax = rect.ymin - U.pixelsize;
      rect.ymin = rect.ymax - (4.0f * U.pixelsize);
      rect.xmax -= EDITORRADIUS;
      rect.xmin += EDITORRADIUS;
      break;
    case RGN_ALIGN_BOTTOM:
      rect.ymin = rect.ymax + U.pixelsize;
      rect.ymax = rect.ymin + (4.0f * U.pixelsize);
      rect.xmax -= EDITORRADIUS;
      rect.xmin += EDITORRADIUS;
      break;
    default:
      return;
  }

  float inner[4] = {1.0f, 1.0f, 1.0f, 0.4f};
  float outline[4] = {0.0f, 0.0f, 0.0f, 0.3f};
  ui::draw_roundbox_4fv_ex(
      &rect, inner, nullptr, 1.0f, outline, 1.0f * U.pixelsize, 2.5f * UI_SCALE_FAC);
}

static void screen_draw_area_drag_tip(
    const wmWindow *win, int x, int y, const ScrArea *source, const std::string &hint)
{
  const char *area_name = IFACE_(ED_area_name(source).c_str());
  const uiFontStyle *fstyle = UI_FSTYLE_TOOLTIP;
  const bTheme *btheme = ui::theme::theme_get();
  const uiWidgetColors *wcol = &btheme->tui.wcol_tooltip;
  float col_fg[4], col_bg[4];
  rgba_uchar_to_float(col_fg, wcol->text);
  rgba_uchar_to_float(col_bg, wcol->inner);

  float scale = fstyle->points * UI_SCALE_FAC / UI_DEFAULT_TOOLTIP_POINTS;
  BLF_size(fstyle->uifont_id, UI_DEFAULT_TOOLTIP_POINTS * scale);

  const float margin = scale * 4.0f;
  const float icon_width = (scale * ICON_DEFAULT_WIDTH / 1.4f);
  const float icon_gap = scale * 3.0f;
  const float line_gap = scale * 5.0f;
  const int line_height = BLF_height_max(fstyle->uifont_id);
  const int descent = BLF_descender(fstyle->uifont_id);
  const float line1_len = BLF_width(fstyle->uifont_id, hint.c_str(), hint.size());
  const float line2_len = BLF_width(fstyle->uifont_id, area_name, BLF_DRAW_STR_DUMMY_MAX);
  const float width = margin + std::max(line1_len, line2_len + icon_width + icon_gap) + margin;
  const float height = margin + line_height + line_gap + line_height + margin;

  /* Position of this hint relative to the mouse position. */
  const int left = std::min(x + int(5.0f * UI_SCALE_FAC),
                            WM_window_native_pixel_x(win) - int(width));
  const int top = std::max(y - int(7.0f * UI_SCALE_FAC), int(height));

  rctf rect;
  rect.xmin = left;
  rect.xmax = left + width;
  rect.ymax = top;
  rect.ymin = top - height;
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv(&rect, true, wcol->roundness * U.widget_unit, col_bg);

  ui::icon_draw_ex(left + margin,
                   top - height + margin + (1.0f * scale),
                   ED_area_icon(source),
                   1.4f / scale,
                   1.0f,
                   0.0f,
                   wcol->text,
                   true,
                   UI_NO_ICON_OVERLAY_TEXT);

  BLF_size(fstyle->uifont_id, UI_DEFAULT_TOOLTIP_POINTS * scale);
  BLF_color4fv(fstyle->uifont_id, col_fg);

  BLF_position(
      fstyle->uifont_id, left + margin, top - margin - line_height + (2.0f * scale), 0.0f);
  BLF_draw(fstyle->uifont_id, hint.c_str(), hint.size());

  BLF_position(fstyle->uifont_id,
               left + margin + icon_width + icon_gap,
               top - height + margin - descent,
               0.0f);
  BLF_draw(fstyle->uifont_id, area_name, BLF_DRAW_STR_DUMMY_MAX);
}

static void screen_draw_area_closed(int xmin, int xmax, int ymin, int ymax, float anim_factor)
{
  /* Darken the area. */
  rctf rect = {float(xmin), float(xmax), float(ymin), float(ymax)};
  float darken[4] = {0.0f, 0.0f, 0.0f, 0.7f * anim_factor};
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(&rect, darken, nullptr, 1.0f, nullptr, U.pixelsize, EDITORRADIUS);
}

void screen_draw_join_highlight(
    const wmWindow *win, ScrArea *sa1, ScrArea *sa2, eScreenDir dir, float anim_factor)
{
  if (dir == SCREEN_DIR_NONE || !sa2) {
    /* Darken source if docking. Done here because it might be a different window.
     * Do not animate this as we don't want to reset every time we change areas. */
    screen_draw_area_closed(
        sa1->totrct.xmin, sa1->totrct.xmax, sa1->totrct.ymin, sa1->totrct.ymax, 1.0f);
    return;
  }

  /* Rect of the combined areas. */
  const bool vertical = SCREEN_DIR_IS_VERTICAL(dir);
  rctf combined{};
  combined.xmin = vertical ? std::max(sa1->totrct.xmin, sa2->totrct.xmin) :
                             std::min(sa1->totrct.xmin, sa2->totrct.xmin);
  combined.xmax = vertical ? std::min(sa1->totrct.xmax, sa2->totrct.xmax) :
                             std::max(sa1->totrct.xmax, sa2->totrct.xmax);
  combined.ymin = vertical ? std::min(sa1->totrct.ymin, sa2->totrct.ymin) :
                             std::max(sa1->totrct.ymin, sa2->totrct.ymin);
  combined.ymax = vertical ? std::max(sa1->totrct.ymax, sa2->totrct.ymax) :
                             std::min(sa1->totrct.ymax, sa2->totrct.ymax);

  int offset1;
  int offset2;
  area_getoffsets(sa1, sa2, dir, &offset1, &offset2);
  if (offset1 < 0 || offset2 > 0) {
    /* Show partial areas that will be closed. */
    if (vertical) {
      if (sa1->totrct.xmin < combined.xmin) {
        screen_draw_area_closed(
            sa1->totrct.xmin, combined.xmin, sa1->totrct.ymin, sa1->totrct.ymax, anim_factor);
      }
      if (sa2->totrct.xmin < combined.xmin) {
        screen_draw_area_closed(
            sa2->totrct.xmin, combined.xmin, sa2->totrct.ymin, sa2->totrct.ymax, anim_factor);
      }
      if (sa1->totrct.xmax > combined.xmax) {
        screen_draw_area_closed(
            combined.xmax, sa1->totrct.xmax, sa1->totrct.ymin, sa1->totrct.ymax, anim_factor);
      }
      if (sa2->totrct.xmax > combined.xmax) {
        screen_draw_area_closed(
            combined.xmax, sa2->totrct.xmax, sa2->totrct.ymin, sa2->totrct.ymax, anim_factor);
      }
    }
    else {
      if (sa1->totrct.ymin < combined.ymin) {
        screen_draw_area_closed(
            sa1->totrct.xmin, sa1->totrct.xmax, sa1->totrct.ymin, combined.ymin, anim_factor);
      }
      if (sa2->totrct.ymin < combined.ymin) {
        screen_draw_area_closed(
            sa2->totrct.xmin, sa2->totrct.xmax, sa2->totrct.ymin, combined.ymin, anim_factor);
      }
      if (sa1->totrct.ymax > combined.ymax) {
        screen_draw_area_closed(
            sa1->totrct.xmin, sa1->totrct.xmax, combined.ymax, sa1->totrct.ymax, anim_factor);
      }
      if (sa2->totrct.ymax > combined.ymax) {
        screen_draw_area_closed(
            sa2->totrct.xmin, sa2->totrct.xmax, combined.ymax, sa2->totrct.ymax, anim_factor);
      }
    }
  }

  /* Outline the combined area. */
  draw_roundbox_corner_set(ui::CNR_ALL);
  float outline[4] = {1.0f, 1.0f, 1.0f, 0.4f * anim_factor};
  float inner[4] = {1.0f, 1.0f, 1.0f, 0.10f * anim_factor};
  ui::draw_roundbox_4fv_ex(&combined, inner, nullptr, 1.0f, outline, U.pixelsize, EDITORRADIUS);

  screen_draw_area_drag_tip(win,
                            win->runtime->eventstate->xy[0],
                            win->runtime->eventstate->xy[1],
                            sa1,
                            IFACE_("Join Areas"));
}

static void rounded_corners(rctf rect, float color[4], int corners)
{
  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);

  const float rad = EDITORRADIUS;

  float vec[4][2] = {
      {0.195, 0.02},
      {0.55, 0.169},
      {0.831, 0.45},
      {0.98, 0.805},
  };
  for (int a = 0; a < 4; a++) {
    mul_v2_fl(vec[a], rad);
  }

  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4fv(color);

  if (corners & ui::CNR_TOP_LEFT) {
    immBegin(GPU_PRIM_TRI_FAN, 7);
    immVertex2f(pos, rect.xmin - 1, rect.ymax);
    immVertex2f(pos, rect.xmin, rect.ymax - rad);
    for (int a = 0; a < 4; a++) {
      immVertex2f(pos, rect.xmin + vec[a][1], rect.ymax - rad + vec[a][0]);
    }
    immVertex2f(pos, rect.xmin + rad, rect.ymax);
    immEnd();
  }

  if (corners & ui::CNR_TOP_RIGHT) {
    immBegin(GPU_PRIM_TRI_FAN, 7);
    immVertex2f(pos, rect.xmax + 1, rect.ymax);
    immVertex2f(pos, rect.xmax - rad, rect.ymax);
    for (int a = 0; a < 4; a++) {
      immVertex2f(pos, rect.xmax - rad + vec[a][0], rect.ymax - vec[a][1]);
    }
    immVertex2f(pos, rect.xmax, rect.ymax - rad);
    immEnd();
  }

  if (corners & ui::CNR_BOTTOM_RIGHT) {
    immBegin(GPU_PRIM_TRI_FAN, 7);
    immVertex2f(pos, rect.xmax + 1, rect.ymin);
    immVertex2f(pos, rect.xmax, rect.ymin + rad);
    for (int a = 0; a < 4; a++) {
      immVertex2f(pos, rect.xmax - vec[a][1], rect.ymin + rad - vec[a][0]);
    }
    immVertex2f(pos, rect.xmax - rad, rect.ymin);
    immEnd();
  }

  if (corners & ui::CNR_BOTTOM_LEFT) {
    immBegin(GPU_PRIM_TRI_FAN, 7);
    immVertex2f(pos, rect.xmin - 1, rect.ymin);
    immVertex2f(pos, rect.xmin + rad, rect.ymin);
    for (int a = 0; a < 4; a++) {
      immVertex2f(pos, rect.xmin + rad - vec[a][0], rect.ymin + vec[a][1]);
    }
    immVertex2f(pos, rect.xmin, rect.ymin + rad);
    immEnd();
  }

  immUnbindProgram();
}

void screen_draw_dock_preview(const wmWindow *win,
                              ScrArea *source,
                              ScrArea *target,
                              AreaDockTarget dock_target,
                              float factor,
                              int x,
                              int y,
                              float anim_factor)
{
  if (dock_target == AreaDockTarget::None) {
    return;
  }

  float outline[4] = {1.0f, 1.0f, 1.0f, 0.4f * anim_factor};
  float inner[4] = {1.0f, 1.0f, 1.0f, 0.1f * anim_factor};
  float border[4];
  ui::theme::get_color_4fv(TH_EDITOR_BORDER, border);
  border[3] *= anim_factor;
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  float half_line_width = float(U.border_width) * UI_SCALE_FAC;

  rctf dest;
  rctf remainder;
  BLI_rctf_rcti_copy(&dest, &target->totrct);
  BLI_rctf_rcti_copy(&remainder, &target->totrct);

  float split;
  int corners = ui::CNR_NONE;

  if (dock_target == AreaDockTarget::Right) {
    split = std::min(dest.xmin + target->winx * (1.0f - factor),
                     dest.xmax - AREAMINX * UI_SCALE_FAC);
    dest.xmin = split + half_line_width;
    remainder.xmax = split - half_line_width;
    corners = ui::CNR_TOP_LEFT | ui::CNR_BOTTOM_LEFT;
  }
  else if (dock_target == AreaDockTarget::Left) {
    split = std::max(dest.xmax - target->winx * (1.0f - factor),
                     dest.xmin + AREAMINX * UI_SCALE_FAC);
    dest.xmax = split - half_line_width;
    remainder.xmin = split + half_line_width;
    corners = ui::CNR_TOP_RIGHT | ui::CNR_BOTTOM_RIGHT;
  }
  else if (dock_target == AreaDockTarget::Top) {
    split = std::min(dest.ymin + target->winy * (1.0f - factor),
                     dest.ymax - HEADERY * UI_SCALE_FAC);
    dest.ymin = split + half_line_width;
    remainder.ymax = split - half_line_width;
    corners = ui::CNR_BOTTOM_RIGHT | ui::CNR_BOTTOM_LEFT;
  }
  else if (dock_target == AreaDockTarget::Bottom) {
    split = std::max(dest.ymax - target->winy * (1.0f - factor),
                     dest.ymin + HEADERY * UI_SCALE_FAC);
    dest.ymax = split - half_line_width;
    remainder.ymin = split + half_line_width;
    corners = ui::CNR_TOP_RIGHT | ui::CNR_TOP_LEFT;
  }

  rounded_corners(dest, border, corners);
  ui::draw_roundbox_4fv_ex(&dest, inner, nullptr, 1.0f, outline, U.pixelsize, EDITORRADIUS);

  if (dock_target != AreaDockTarget::Center) {
    /* Darken the split position itself. */
    if (ELEM(dock_target, AreaDockTarget::Right, AreaDockTarget::Left)) {
      dest.xmin = split - half_line_width;
      dest.xmax = split + half_line_width;
    }
    else {
      dest.ymin = split - half_line_width;
      dest.ymax = split + half_line_width;
    }
    ui::draw_roundbox_4fv(&dest, true, 0.0f, border);
  }

  screen_draw_area_drag_tip(win,
                            x,
                            y,
                            source,
                            dock_target == AreaDockTarget::Center ? IFACE_("Replace this area") :
                                                                    IFACE_("Move area here"));
}

void screen_draw_split_preview(ScrArea *area, const eScreenAxis dir_axis, const float factor)
{
  float outline[4] = {1.0f, 1.0f, 1.0f, 0.4f};
  float inner[4] = {1.0f, 1.0f, 1.0f, 0.10f};
  float border[4];
  ui::theme::get_color_4fv(TH_EDITOR_BORDER, border);
  draw_roundbox_corner_set(ui::CNR_ALL);

  rctf rect;
  BLI_rctf_rcti_copy(&rect, &area->totrct);

  if (factor < 0.0001 || factor > 0.9999) {
    /* Highlight the entire area. */
    ui::draw_roundbox_4fv_ex(&rect, inner, nullptr, 1.0f, outline, U.pixelsize, EDITORRADIUS);
    return;
  }

  float x = (1 - factor) * rect.xmin + factor * rect.xmax;
  float y = (1 - factor) * rect.ymin + factor * rect.ymax;
  x = std::clamp(x, rect.xmin, rect.xmax);
  y = std::clamp(y, rect.ymin, rect.ymax);
  float half_line_width = float(U.border_width) * UI_SCALE_FAC;

  /* Outlined rectangle to left/above split position. */
  rect.xmax = (dir_axis == SCREEN_AXIS_V) ? x - half_line_width : rect.xmax;
  rect.ymax = (dir_axis == SCREEN_AXIS_H) ? y - half_line_width : rect.ymax;

  rounded_corners(rect,
                  border,
                  (dir_axis == SCREEN_AXIS_H) ? ui::CNR_TOP_RIGHT | ui::CNR_TOP_LEFT :
                                                ui::CNR_BOTTOM_RIGHT | ui::CNR_TOP_RIGHT);
  ui::draw_roundbox_4fv_ex(&rect, inner, nullptr, 1.0f, outline, U.pixelsize, EDITORRADIUS);

  /* Outlined rectangle to right/below split position. */
  if (dir_axis == SCREEN_AXIS_H) {
    rect.ymin = y + half_line_width;
    rect.ymax = area->totrct.ymax;
  }
  else {
    rect.xmin = x + half_line_width;
    rect.xmax = area->totrct.xmax;
  }

  rounded_corners(rect,
                  border,
                  (dir_axis == SCREEN_AXIS_H) ? ui::CNR_BOTTOM_RIGHT | ui::CNR_BOTTOM_LEFT :
                                                ui::CNR_BOTTOM_LEFT | ui::CNR_TOP_LEFT);
  ui::draw_roundbox_4fv_ex(&rect, inner, nullptr, 1.0f, outline, U.pixelsize, EDITORRADIUS);

  /* Darken the split position itself. */
  if (dir_axis == SCREEN_AXIS_H) {
    rect.ymin = y - half_line_width;
    rect.ymax = y + half_line_width;
  }
  else {
    rect.xmin = x - half_line_width;
    rect.xmax = x + half_line_width;
  }
  ui::draw_roundbox_4fv(&rect, true, 0.0f, border);
}

struct AreaAnimateHighlightData {
  wmWindow *win;
  bScreen *screen;
  rctf rect;
  float inner[4];
  float outline[4];
  double start_time;
  double end_time;
  void *draw_callback;
};

static void area_animate_highlight_cb(const wmWindow * /*win*/, void *userdata)
{
  const AreaAnimateHighlightData *data = static_cast<const AreaAnimateHighlightData *>(userdata);

  double now = BLI_time_now_seconds();
  if (now > data->end_time) {
    WM_draw_cb_exit(data->win, data->draw_callback);
    MEM_delete(const_cast<AreaAnimateHighlightData *>(data));
    data = nullptr;
    return;
  }

  const float factor = pow((now - data->start_time) / (data->end_time - data->start_time), 2);
  const bool do_inner = data->inner[3] > 0.0f;
  const bool do_outline = data->outline[3] > 0.0f;

  float inner_color[4];
  if (do_inner) {
    inner_color[0] = data->inner[0];
    inner_color[1] = data->inner[1];
    inner_color[2] = data->inner[2];
    inner_color[3] = (1.0f - factor) * data->inner[3];
  }

  float outline_color[4];
  if (do_outline) {
    outline_color[0] = data->outline[0];
    outline_color[1] = data->outline[1];
    outline_color[2] = data->outline[2];
    outline_color[3] = (1.0f - factor) * data->outline[3];
  }

  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(&data->rect,
                           do_inner ? inner_color : nullptr,
                           nullptr,
                           1.0f,
                           do_outline ? outline_color : nullptr,
                           U.pixelsize,
                           EDITORRADIUS);

  data->screen->do_refresh = true;
}

void screen_animate_area_highlight(wmWindow *win,
                                   bScreen *screen,
                                   const rcti *rect,
                                   float inner[4],
                                   float outline[4],
                                   float seconds)
{
  /* Disabling for now, see #147487. This can cause memory leaks since the
   * data is only freed when the animation completes, which might not happen
   * during automated tests. Freeing wmWindow->runtime->drawcalls on window close might
   * be enough, but will have to be investigated. */
  return;

  AreaAnimateHighlightData *data = MEM_new_zeroed<AreaAnimateHighlightData>(
      "screen_animate_area_highlight");
  data->win = win;
  data->screen = screen;
  BLI_rctf_rcti_copy(&data->rect, rect);
  if (inner) {
    copy_v4_v4(data->inner, inner);
  }
  if (outline) {
    copy_v4_v4(data->outline, outline);
  }
  data->start_time = BLI_time_now_seconds();
  data->end_time = data->start_time + seconds;
  data->draw_callback = WM_draw_cb_activate(win, area_animate_highlight_cb, data);
}

/* -------------------------------------------------------------------- */
/** \name Unity-Style Tab Strip & Tab Docking Preview Drawing
 * \{ */

static void unity_mix_color3(float r_out[4],
                             const float a[4],
                             const float b[4],
                             const float t,
                             const float alpha = 1.0f)
{
  r_out[0] = a[0] + (b[0] - a[0]) * t;
  r_out[1] = a[1] + (b[1] - a[1]) * t;
  r_out[2] = a[2] + (b[2] - a[2]) * t;
  r_out[3] = alpha;
}

void screen_draw_unity_tabbars(wmWindow *win, ScrArea *active_area)
{
  if (win == nullptr) {
    return;
  }
  bScreen *screen = WM_window_get_active_screen(win);
  if (screen == nullptr) {
    return;
  }

  const float scale = UI_SCALE_FAC;
  const int mouse_xy[2] = {
      (win->runtime && win->runtime->eventstate) ? win->runtime->eventstate->xy[0] : -99999,
      (win->runtime && win->runtime->eventstate) ? win->runtime->eventstate->xy[1] : -99999,
  };

  ui::theme::bThemeState theme_state;
  ui::theme::theme_store(&theme_state);

  uiFontStyle tab_fstyle = *UI_FSTYLE_WIDGET;
  tab_fstyle.points = std::max(8.0f, tab_fstyle.points * 0.94f);
  tab_fstyle.bold = 0;
  tab_fstyle.italic = 0;
  tab_fstyle.shadow = 0;
  ui::fontstyle_set(&tab_fstyle);
  const int font_id = tab_fstyle.uifont_id;
  BLF_disable(font_id, BLF_BOLD | BLF_ITALIC | BLF_SHADOW);
  const int font_asc = BLF_ascender(font_id);
  const int font_desc = BLF_descender(font_id);

  GPU_blend(GPU_BLEND_ALPHA);

  for (ScrArea &area : screen->areabase) {
    if (!ED_area_has_unity_tabbar(screen, &area)) {
      continue;
    }

    UnityTabBarLayout layout;
    ED_area_unity_tabbar_layout_calc(nullptr, win, screen, &area, &layout);
    if (BLI_rcti_size_x(&layout.bar_rect) <= 2 || BLI_rcti_size_y(&layout.bar_rect) <= 2) {
      continue;
    }

    ui::theme::theme_set(area.spacetype, RGN_TYPE_HEADER);

    float col_border[4], col_header[4], col_text[4], col_text_hi[4], col_accent[4];
    ui::theme::get_color_4fv(TH_EDITOR_BORDER, col_border);
    ui::theme::get_color_4fv(TH_HEADER, col_header);
    ui::theme::get_color_4fv(TH_TEXT, col_text);
    ui::theme::get_color_4fv(TH_TEXT_HI, col_text_hi);
    ui::theme::get_color_4fv(TH_EDITOR_OUTLINE_ACTIVE, col_accent);

    /* Recessed dark Unity tab strip background. */
    float col_strip_bg[4];
    unity_mix_color3(col_strip_bg, col_border, col_header, 0.24f, 1.0f);

    rctf bar_rect_f;
    BLI_rctf_rcti_copy(&bar_rect_f, &layout.bar_rect);
    bar_rect_f.xmax += 1.0f;
    bar_rect_f.ymax += 1.0f;

    GPU_scissor(layout.bar_rect.xmin,
                layout.bar_rect.ymin,
                BLI_rcti_size_x(&layout.bar_rect) + 1,
                BLI_rcti_size_y(&layout.bar_rect) + 1);
    GPU_scissor_test(true);

    ui::draw_roundbox_corner_set(ui::CNR_TOP_LEFT | ui::CNR_TOP_RIGHT);
    ui::draw_roundbox_4fv(&bar_rect_f, true, EDITORRADIUS, col_strip_bg);

    /* Subtle 1px bottom baseline under inactive strip area. */
    {
      float col_line[4] = {0.0f, 0.0f, 0.0f, 0.36f};
      rctf line_r = {bar_rect_f.xmin,
                     bar_rect_f.xmax,
                     float(layout.bar_rect.ymin),
                     float(layout.bar_rect.ymin) + U.pixelsize};
      ui::draw_roundbox_corner_set(ui::CNR_NONE);
      ui::draw_roundbox_4fv(&line_r, true, 0.0f, col_line);
    }

    const float tab_radius = 4.0f * scale;
    const bool is_panel_active = (&area == active_area);

    /* Draw tabs left-to-right. */
    for (const UnityTabItemLayout &tab : layout.tabs) {
      if (BLI_rcti_size_x(&tab.tab_rect) <= 2) {
        continue;
      }
      const bool tab_hovered = BLI_rcti_isect_pt_v(&tab.tab_rect, mouse_xy);
      const bool close_hovered = tab.show_close && BLI_rcti_isect_pt_v(&tab.close_rect, mouse_xy);

      rctf tab_rf;
      BLI_rctf_rcti_copy(&tab_rf, &tab.tab_rect);
      tab_rf.xmax += 1.0f;
      tab_rf.ymax += 1.0f;

      float col_tab[4];
      if (tab.is_active) {
        /* Active tab merges directly into the header background below. */
        copy_v4_v4(col_tab, col_header);
        col_tab[3] = 1.0f;
      }
      else if (tab_hovered) {
        unity_mix_color3(col_tab, col_border, col_header, 0.78f, 1.0f);
      }
      else {
        unity_mix_color3(col_tab, col_border, col_header, 0.50f, 1.0f);
      }

      ui::draw_roundbox_corner_set(ui::CNR_TOP_LEFT | ui::CNR_TOP_RIGHT);
      ui::draw_roundbox_4fv(&tab_rf, true, tab_radius, col_tab);

      /* Top 2px Unity active-tab accent line. */
      if (tab.is_active) {
        float top_col[4];
        if (is_panel_active) {
          copy_v4_v4(top_col, col_accent);
          top_col[3] = 0.95f;
        }
        else {
          top_col[0] = top_col[1] = top_col[2] = 1.0f;
          top_col[3] = 0.18f;
        }
        rctf accent_rf = {tab_rf.xmin + 1.0f * scale,
                          tab_rf.xmax - 1.0f * scale,
                          tab_rf.ymax - std::max(1.5f, 2.0f * scale),
                          tab_rf.ymax};
        ui::draw_roundbox_corner_set(ui::CNR_TOP_LEFT | ui::CNR_TOP_RIGHT);
        ui::draw_roundbox_4fv(&accent_rf, true, 1.5f * scale, top_col);
      }

      /* Scissor to individual tab so long titles never bleed into neighbors. */
      GPU_scissor(tab.tab_rect.xmin,
                  tab.tab_rect.ymin,
                  BLI_rcti_size_x(&tab.tab_rect) + 1,
                  BLI_rcti_size_y(&tab.tab_rect) + 1);

      const float content_alpha = tab.is_active ? 0.98f : (tab_hovered ? 0.88f : 0.64f);
      uchar icon_rgba[4];
      rgba_float_to_uchar(icon_rgba, tab.is_active ? col_text_hi : col_text);

      const float icon_x = float(tab.tab_rect.xmin) + 6.0f * scale;
      const float icon_y = float(BLI_rcti_cent_y(&tab.tab_rect)) - (6.8f * scale);
      if (BLI_rcti_size_x(&tab.tab_rect) >= round_fl_to_int(26.0f * scale)) {
        ui::icon_draw_ex(icon_x,
                         icon_y,
                         tab.icon,
                         UI_INV_SCALE_FAC * 1.18f,
                         content_alpha,
                         0.0f,
                         icon_rgba,
                         true,
                         UI_NO_ICON_OVERLAY_TEXT);
      }

      const bool draw_close = tab.show_close && (tab.is_active || tab_hovered);
      const float text_xmin = icon_x + 18.0f * scale;
      const float text_xmax = draw_close ? (float(tab.close_rect.xmin) - 5.0f * scale) :
                                           (float(tab.tab_rect.xmax) - 6.0f * scale);

      if (text_xmax > text_xmin + 6.0f * scale) {
        ui::fontstyle_set(&tab_fstyle);
        BLF_disable(font_id, BLF_BOLD | BLF_ITALIC | BLF_SHADOW);
        float tcol[4];
        copy_v4_v4(tcol, tab.is_active ? col_text_hi : col_text);
        tcol[3] = content_alpha;
        BLF_color4fv(font_id, tcol);
        BLF_enable(font_id, BLF_CLIPPING);
        BLF_clipping(
            font_id, text_xmin, float(tab.tab_rect.ymin), text_xmax, float(tab.tab_rect.ymax));
        const float text_y = float(BLI_rcti_cent_y(&tab.tab_rect)) -
                             float(font_asc + font_desc) * 0.5f;
        BLF_position(font_id, text_xmin, text_y, 0.0f);
        BLF_draw(font_id, tab.title, strlen(tab.title));
        BLF_disable(font_id, BLF_CLIPPING);
      }

      if (draw_close) {
        if (close_hovered) {
          rctf crf;
          BLI_rctf_rcti_copy(&crf, &tab.close_rect);
          crf.xmax += 1.0f;
          crf.ymax += 1.0f;
          float hover_pill[4] = {1.0f, 1.0f, 1.0f, 0.14f};
          ui::draw_roundbox_corner_set(ui::CNR_ALL);
          ui::draw_roundbox_4fv(&crf, true, 3.0f * scale, hover_pill);
        }
        /* Draw crisp geometric '×' close cross centered in close_rect. */
        const float cx = float(tab.close_rect.xmin + tab.close_rect.xmax + 1) * 0.5f;
        const float cy = float(tab.close_rect.ymin + tab.close_rect.ymax + 1) * 0.5f;
        const float r = 3.2f * scale;
        GPUVertFormat *fmt = immVertexFormat();
        const uint pos = GPU_vertformat_attr_add(fmt, "pos", gpu::VertAttrType::SFLOAT_32_32);
        immBindBuiltinProgram(GPU_SHADER_3D_POLYLINE_UNIFORM_COLOR);
        float viewport[4];
        GPU_viewport_size_get_f(viewport);
        immUniform2fv("viewportSize", &viewport[2]);
        immUniform1f("lineWidth", std::max(1.0f, 1.35f * U.pixelsize));
        float xcol[4];
        copy_v4_v4(xcol, col_text_hi);
        xcol[3] = close_hovered ? 0.98f : 0.58f;
        immUniformColor4fv(xcol);
        immBegin(GPU_PRIM_LINES, 4);
        immVertex2f(pos, cx - r, cy - r);
        immVertex2f(pos, cx + r, cy + r);
        immVertex2f(pos, cx - r, cy + r);
        immVertex2f(pos, cx + r, cy - r);
        immEnd();
        immUnbindProgram();
      }
    }

    /* Restore scissor to full bar_rect for right-hand '+' and '⋮' buttons. */
    GPU_scissor(layout.bar_rect.xmin,
                layout.bar_rect.ymin,
                BLI_rcti_size_x(&layout.bar_rect) + 1,
                BLI_rcti_size_y(&layout.bar_rect) + 1);

    /* '+' Add Tab button. */
    if (BLI_rcti_size_x(&layout.add_rect) >= round_fl_to_int(12.0f * scale)) {
      const bool add_hovered = BLI_rcti_isect_pt_v(&layout.add_rect, mouse_xy);
      if (add_hovered) {
        rctf arf;
        BLI_rctf_rcti_copy(&arf, &layout.add_rect);
        arf.xmax += 1.0f;
        arf.ymax += 1.0f;
        float hover_col[4] = {1.0f, 1.0f, 1.0f, 0.12f};
        ui::draw_roundbox_corner_set(ui::CNR_ALL);
        ui::draw_roundbox_4fv(&arf, true, 3.5f * scale, hover_col);
      }
      const float cx = float(layout.add_rect.xmin + layout.add_rect.xmax + 1) * 0.5f;
      const float cy = float(layout.add_rect.ymin + layout.add_rect.ymax + 1) * 0.5f;
      const float r = 4.2f * scale;
      GPUVertFormat *fmt = immVertexFormat();
      const uint pos = GPU_vertformat_attr_add(fmt, "pos", gpu::VertAttrType::SFLOAT_32_32);
      immBindBuiltinProgram(GPU_SHADER_3D_POLYLINE_UNIFORM_COLOR);
      float viewport[4];
      GPU_viewport_size_get_f(viewport);
      immUniform2fv("viewportSize", &viewport[2]);
      immUniform1f("lineWidth", std::max(1.0f, 1.45f * U.pixelsize));
      float pcol[4];
      copy_v4_v4(pcol, col_text_hi);
      pcol[3] = add_hovered ? 0.96f : 0.68f;
      immUniformColor4fv(pcol);
      immBegin(GPU_PRIM_LINES, 4);
      immVertex2f(pos, cx - r, cy);
      immVertex2f(pos, cx + r, cy);
      immVertex2f(pos, cx, cy - r);
      immVertex2f(pos, cx, cy + r);
      immEnd();
      immUnbindProgram();
    }

    /* '⋮' Kebab Panel Menu button (3 crisp vertical dots). */
    if (BLI_rcti_size_x(&layout.menu_rect) >= round_fl_to_int(12.0f * scale)) {
      const bool menu_hovered = BLI_rcti_isect_pt_v(&layout.menu_rect, mouse_xy);
      if (menu_hovered) {
        rctf mrf;
        BLI_rctf_rcti_copy(&mrf, &layout.menu_rect);
        mrf.xmax += 1.0f;
        mrf.ymax += 1.0f;
        float hover_col[4] = {1.0f, 1.0f, 1.0f, 0.12f};
        ui::draw_roundbox_corner_set(ui::CNR_ALL);
        ui::draw_roundbox_4fv(&mrf, true, 3.5f * scale, hover_col);
      }
      const float cx = float(layout.menu_rect.xmin + layout.menu_rect.xmax + 1) * 0.5f;
      const float cy = float(layout.menu_rect.ymin + layout.menu_rect.ymax + 1) * 0.5f;
      const float dot_r = std::max(1.1f, 1.25f * scale);
      const float step = 4.0f * scale;
      float dcol[4];
      copy_v4_v4(dcol, col_text_hi);
      dcol[3] = menu_hovered ? 0.96f : 0.68f;
      ui::draw_roundbox_corner_set(ui::CNR_ALL);
      for (int d = -1; d <= 1; d++) {
        const float dy = cy + float(d) * step;
        rctf dot_rect = {cx - dot_r, cx + dot_r, dy - dot_r, dy + dot_r};
        ui::draw_roundbox_4fv(&dot_rect, true, dot_r, dcol);
      }
    }

    GPU_scissor_test(false);
  }

  GPU_blend(GPU_BLEND_NONE);
  ui::theme::theme_restore(&theme_state);
}

void screen_draw_unity_tab_dock_preview(const wmWindow *win,
                                        ScrArea *target_area,
                                        const AreaDockTarget dock_target,
                                        const float factor,
                                        const int insert_tab_index,
                                        const char *tab_title,
                                        const int tab_icon,
                                        const int cursor_x,
                                        const int cursor_y)
{
  if (win == nullptr || target_area == nullptr || dock_target == AreaDockTarget::None) {
    return;
  }

  GPU_blend(GPU_BLEND_ALPHA);

  float accent[4];
  ui::theme::get_color_4fv(TH_EDITOR_OUTLINE_ACTIVE, accent);

  if (dock_target == AreaDockTarget::Center) {
    /* Highlight target panel + insertion marker on its Unity tab strip. */
    float outline[4] = {accent[0], accent[1], accent[2], 0.85f};
    float inner[4] = {accent[0], accent[1], accent[2], 0.12f};
    rctf area_rf;
    BLI_rctf_rcti_copy(&area_rf, &target_area->totrct);
    ui::draw_roundbox_corner_set(ui::CNR_ALL);
    ui::draw_roundbox_4fv_ex(&area_rf, inner, nullptr, 1.0f, outline, 2.0f * U.pixelsize, EDITORRADIUS);

    const bScreen *screen = WM_window_get_active_screen(win);
    if (ED_area_has_unity_tabbar(screen, target_area)) {
      UnityTabBarLayout layout;
      ED_area_unity_tabbar_layout_calc(nullptr, win, screen, target_area, &layout);
      int marker_x = layout.bar_rect.xmin + round_fl_to_int(4.0f * UI_SCALE_FAC);
      if (!layout.tabs.is_empty()) {
        if (insert_tab_index >= 0 && insert_tab_index < int(layout.tabs.size())) {
          marker_x = layout.tabs[insert_tab_index].tab_rect.xmin;
        }
        else {
          marker_x = layout.tabs.last().tab_rect.xmax + 1;
        }
      }
      const float mw = std::max(2.0f, 3.0f * UI_SCALE_FAC);
      rctf marker_rf = {float(marker_x) - mw * 0.5f,
                        float(marker_x) + mw * 0.5f,
                        float(layout.bar_rect.ymin) + 1.0f,
                        float(layout.bar_rect.ymax)};
      float marker_col[4] = {accent[0], accent[1], accent[2], 0.98f};
      ui::draw_roundbox_corner_set(ui::CNR_ALL);
      ui::draw_roundbox_4fv(&marker_rf, true, mw * 0.5f, marker_col);
    }
  }
  else {
    /* Draw split-dock zone preview on target_area. */
    rctf dest;
    BLI_rctf_rcti_copy(&dest, &target_area->totrct);
    const float half_line = float(U.border_width) * UI_SCALE_FAC;
    const float clamped_fac = std::clamp(factor, 0.15f, 0.85f);
    if (dock_target == AreaDockTarget::Right) {
      dest.xmin = std::min(dest.xmin + target_area->winx * (1.0f - clamped_fac),
                           dest.xmax - AREAMINX * UI_SCALE_FAC) +
                  half_line;
    }
    else if (dock_target == AreaDockTarget::Left) {
      dest.xmax = std::max(dest.xmax - target_area->winx * (1.0f - clamped_fac),
                           dest.xmin + AREAMINX * UI_SCALE_FAC) -
                  half_line;
    }
    else if (dock_target == AreaDockTarget::Top) {
      dest.ymin = std::min(dest.ymin + target_area->winy * (1.0f - clamped_fac),
                           dest.ymax - HEADERY * UI_SCALE_FAC) +
                  half_line;
    }
    else if (dock_target == AreaDockTarget::Bottom) {
      dest.ymax = std::max(dest.ymax - target_area->winy * (1.0f - clamped_fac),
                           dest.ymin + HEADERY * UI_SCALE_FAC) -
                  half_line;
    }
    float outline[4] = {accent[0], accent[1], accent[2], 0.85f};
    float inner[4] = {accent[0], accent[1], accent[2], 0.18f};
    ui::draw_roundbox_corner_set(ui::CNR_ALL);
    ui::draw_roundbox_4fv_ex(&dest, inner, nullptr, 1.0f, outline, 2.0f * U.pixelsize, EDITORRADIUS);
  }

  /* Draw compact floating tab badge next to cursor. */
  const uiFontStyle *fstyle = UI_FSTYLE_TOOLTIP;
  const bTheme *btheme = ui::theme::theme_get();
  const uiWidgetColors *wcol = &btheme->tui.wcol_tooltip;
  float col_fg[4], col_bg[4];
  rgba_uchar_to_float(col_fg, wcol->text);
  rgba_uchar_to_float(col_bg, wcol->inner);
  col_bg[3] = 0.94f;

  const float scale = fstyle->points * UI_SCALE_FAC / UI_DEFAULT_TOOLTIP_POINTS;
  BLF_size(fstyle->uifont_id, UI_DEFAULT_TOOLTIP_POINTS * scale);
  const char *hint = (dock_target == AreaDockTarget::Center) ? IFACE_("Dock as Tab") :
                                                               IFACE_("Split & Dock");
  const float margin = 5.0f * scale;
  const float icon_w = (scale * ICON_DEFAULT_WIDTH / 1.35f);
  const int lh = BLF_height_max(fstyle->uifont_id);
  const int desc = BLF_descender(fstyle->uifont_id);
  const float w1 = BLF_width(fstyle->uifont_id, hint, strlen(hint));
  const float w2 = BLF_width(fstyle->uifont_id, tab_title, strlen(tab_title)) + icon_w + 4.0f * scale;
  const float box_w = margin * 2.0f + std::max(w1, w2);
  const float box_h = margin * 2.0f + lh * 2.0f + 4.0f * scale;

  const int left = std::clamp(cursor_x + int(10.0f * UI_SCALE_FAC),
                              0,
                              std::max(0, WM_window_native_pixel_x(win) - int(box_w)));
  const int top = std::clamp(cursor_y - int(8.0f * UI_SCALE_FAC),
                             int(box_h),
                             std::max(int(box_h), WM_window_native_pixel_y(win)));

  rctf tip_rf = {float(left), float(left) + box_w, float(top) - box_h, float(top)};
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(&tip_rf, col_bg, nullptr, 1.0f, accent, U.pixelsize, 4.0f * scale);

  ui::icon_draw_ex(left + margin,
                   top - box_h + margin + 1.0f * scale,
                   tab_icon,
                   1.35f / scale,
                   1.0f,
                   0.0f,
                   wcol->text,
                   true,
                   UI_NO_ICON_OVERLAY_TEXT);

  BLF_color4fv(fstyle->uifont_id, col_fg);
  BLF_position(fstyle->uifont_id, left + margin, top - margin - lh + 1.0f * scale, 0.0f);
  BLF_draw(fstyle->uifont_id, hint, strlen(hint));
  BLF_position(fstyle->uifont_id,
               left + margin + icon_w + 4.0f * scale,
               top - box_h + margin - desc,
               0.0f);
  BLF_draw(fstyle->uifont_id, tab_title, strlen(tab_title));

  GPU_blend(GPU_BLEND_NONE);
}

/** \} */

}  // namespace blender
