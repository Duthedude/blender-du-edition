/* SPDX-FileCopyrightText: 2008 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edscr
 */

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "MEM_guardedalloc.h"

#include "DNA_userdef_types.h"

#include "BLI_linklist.hh"
#include "BLI_listbase.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_path_utils.hh"
#include "BLI_rand.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"
#include "BLI_string_utils.hh"
#include "BLI_utildefines.hh"

#include "BKE_appdir.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_main.hh"
#include "BKE_screen.hh"
#include "BKE_workspace.hh"

#include "BLT_translation.hh"

#include "DEG_depsgraph.hh"

#include "RNA_access.hh"
#include "RNA_enum_types.hh"

#include "WM_api.hh"
#include "WM_message.hh"
#include "WM_toolsystem.hh"
#include "WM_types.hh"

#include "ED_asset_shelf.hh"
#include "ED_buttons.hh"
#include "ED_image.hh"
#include "ED_ime.hh"
#include "ED_screen.hh"
#include "ED_screen_types.hh"
#include "ED_space_api.hh"
#include "ED_time_scrub_ui.hh"
#include "ED_userpref.hh"
#include "BKE_camera.h"
#include "ED_view3d.hh"

#include "GPU_framebuffer.hh"
#include "GPU_immediate.hh"
#include "GPU_immediate_util.hh"
#include "GPU_matrix.hh"
#include "GPU_platform.hh"
#include "GPU_state.hh"

#include "BLF_api.hh"

#include "IMB_metadata.hh"

#include "UI_interface.hh"
#include "UI_interface_c.hh"
#include "UI_interface_icons.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "UI_view2d.hh"

#include "wm_window.hh"

#include "screen_intern.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Region & Area Listen/Refresh
 * \{ */

static void region_draw_gradient(const ARegion *region)
{
  if (region->v2d.cur.xmax >= region->v2d.tot.xmax) {
    /* No overflow. */
    return;
  }

  float opaque[4];
  ui::theme::get_color_4fv(TH_HEADER, opaque);
  float transparent[4];
  ui::theme::get_color_3fv(TH_HEADER, transparent);
  transparent[3] = 0.0f;

  rctf rect{};
  rect.xmax = BLI_rcti_size_x(&region->winrct) + 1;
  rect.xmin = rect.xmax - (25.0f * UI_SCALE_FAC);
  rect.ymin = 0.0f;
  rect.ymax = BLI_rcti_size_y(&region->winrct) + 1;
  ui::draw_roundbox_4fv_ex(&rect, opaque, transparent, 0.0f, nullptr, 0.0f, 0.0f);
}

void ED_region_pixelspace(const ARegion *region)
{
  wmOrtho2_region_pixelspace(region);
  GPU_matrix_identity_set();
}

void ED_region_do_listen(wmRegionListenerParams *params)
{
  ARegion *region = params->region;
  const wmNotifier *notifier = params->notifier;

  /* generic notes first */
  switch (notifier->category) {
    case NC_WM:
      if (notifier->data == ND_FILEREAD) {
        ED_region_tag_redraw(region);
      }
      break;
    case NC_WINDOW:
      ED_region_tag_redraw(region);
      break;
    case NC_UI:
      if (notifier->data == ND_UI_FONT) {
        ui::invalidate_text_wrap_cache(*region);
        ED_region_tag_redraw(region);
        ED_region_tag_refresh_ui(region);
      }
      break;
  }

  if (region->runtime->type && region->runtime->type->listener) {
    region->runtime->type->listener(params);
  }

  for (ui::Block &block : region->runtime->uiblocks) {
    block_listen(&block, params);
  }

  for (uiList &list : region->ui_lists) {
    if (list.type && list.type->listener) {
      list.type->listener(&list, params);
    }
  }
}

void ED_area_do_listen(wmSpaceTypeListenerParams *params)
{
  /* no generic notes? */
  if (params->area->type && params->area->type->listener) {
    params->area->type->listener(params);
  }
}

void ED_area_do_refresh(bContext *C, ScrArea *area)
{
  /* no generic notes? */
  if (area->type && area->type->refresh) {
    area->type->refresh(C, area);
  }
  area->do_refresh = false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Action Zone & Status Text Drawing
 * \{ */

/**
 * \brief Corner widget use for quitting full-screen.
 */
static void area_draw_azone_fullscreen(short /*x1*/, short /*y1*/, short x2, short y2, float alpha)
{
  ui::icon_draw_ex(x2 - U.widget_unit,
                   y2 - U.widget_unit,
                   ICON_FULLSCREEN_EXIT,
                   UI_INV_SCALE_FAC,
                   min_ff(alpha, 0.75f),
                   0.0f,
                   nullptr,
                   false,
                   UI_NO_ICON_OVERLAY_TEXT);
}

/**
 * \brief Corner widgets use for dragging and splitting the view.
 */
static void area_draw_azone(ScrArea *area, ARegion *region, AZone *az)
{
  if (U.window_management_mode == USER_WM_UNITY) {
    return;
  }
  if (region->regiontype != RGN_TYPE_HEADER || !(U.uiflag & USER_AREA_CORNER_HANDLE)) {
    return;
  }

  if (az->x1 < area->totrct.xmin + 1) {
    if ((region->alignment == RGN_ALIGN_TOP && az->y2 > area->totrct.ymax - 1) ||
        (region->alignment == RGN_ALIGN_BOTTOM && az->y1 < area->totrct.ymin + 1))
    {
      ui::icon_draw_alpha(
          float(az->x1) + UI_SCALE_FAC, float(az->y1) + (6.0f * UI_SCALE_FAC), ICON_GRIP_V, 0.4f);
    }
  }
}

/**
 * \brief Edge widgets to show hidden panels such as the toolbar and headers.
 */
static void draw_azone_arrow(float x1, float y1, float x2, float y2, AZEdge edge)
{
  const float size = 0.2f * U.widget_unit;
  const float l = 1.0f;  /* arrow length */
  const float s = 0.25f; /* arrow thickness */
  const float hl = l / 2.0f;
  const float points[6][2] = {
      {0, -hl}, {l, hl}, {l - s, hl + s}, {0, s + s - hl}, {s - l, hl + s}, {-l, hl}};
  const float center[2] = {(x1 + x2) / 2, (y1 + y2) / 2};

  int axis;
  int sign;
  switch (edge) {
    case AE_BOTTOM_TO_TOPLEFT:
      axis = 0;
      sign = 1;
      break;
    case AE_TOP_TO_BOTTOMRIGHT:
      axis = 0;
      sign = -1;
      break;
    case AE_LEFT_TO_TOPRIGHT:
      axis = 1;
      sign = 1;
      break;
    case AE_RIGHT_TO_TOPLEFT:
      axis = 1;
      sign = -1;
      break;
    default:
      BLI_assert(0);
      return;
  }

  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);

  GPU_blend(GPU_BLEND_ALPHA);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  float color[4];
  ui::theme::get_color_4fv(TH_TEXT, color);
  color[3] = 0.6f;
  immUniformColor4fv(color);

  immBegin(GPU_PRIM_TRI_FAN, 6);
  for (int i = 0; i < 6; i++) {
    if (axis == 0) {
      immVertex2f(pos, center[0] + points[i][0] * size, center[1] + points[i][1] * sign * size);
    }
    else {
      immVertex2f(pos, center[0] + points[i][1] * sign * size, center[1] + points[i][0] * size);
    }
  }
  immEnd();

  immUnbindProgram();
  GPU_blend(GPU_BLEND_NONE);
}

static void region_draw_azone_tab_arrow(ScrArea *area, ARegion *region, AZone *az)
{
  GPU_blend(GPU_BLEND_ALPHA);

  /* add code to draw region hidden as 'too small' */
  switch (az->edge) {
    case AE_TOP_TO_BOTTOMRIGHT:
      ui::draw_roundbox_corner_set(ui::CNR_TOP_LEFT | ui::CNR_TOP_RIGHT);
      break;
    case AE_BOTTOM_TO_TOPLEFT:
      ui::draw_roundbox_corner_set(ui::CNR_BOTTOM_RIGHT | ui::CNR_BOTTOM_LEFT);
      break;
    case AE_LEFT_TO_TOPRIGHT:
      ui::draw_roundbox_corner_set(ui::CNR_TOP_LEFT | ui::CNR_BOTTOM_LEFT);
      break;
    case AE_RIGHT_TO_TOPLEFT:
      ui::draw_roundbox_corner_set(ui::CNR_TOP_RIGHT | ui::CNR_BOTTOM_RIGHT);
      break;
  }

  /* Workaround for different color spaces between normal areas and the ones using GPUViewports. */
  float alpha = WM_region_use_viewport(area, region) ? 0.6f : 0.4f;
  float color[4];
  ui::theme::get_color_4fv(TH_HEADER, color);
  color[3] = std::max(color[3], alpha);

  rctf rect{};
  /* Hit size is a bit larger than visible background. */
  rect.xmin = float(az->x1) + U.pixelsize;
  rect.xmax = float(az->x2) - U.pixelsize;
  rect.ymin = float(az->y1) + U.pixelsize;
  rect.ymax = float(az->y2) - U.pixelsize;
  ui::draw_roundbox_aa(&rect, true, 4.0f, color);

  draw_azone_arrow(float(az->x1), float(az->y1), float(az->x2), float(az->y2), az->edge);
}

static void area_azone_tag_update(ScrArea *area)
{
  area->flag |= AREA_FLAG_ACTIONZONES_UPDATE;
}

static void region_draw_azones(ScrArea *area, ARegion *region)
{
  if (!area) {
    return;
  }

  GPU_line_width(1.0f);
  GPU_blend(GPU_BLEND_ALPHA);

  GPU_matrix_push();
  GPU_matrix_translate_2f(-region->winrct.xmin, -region->winrct.ymin);

  for (AZone &az : area->actionzones) {
    /* test if action zone is over this region */
    rcti azrct;
    BLI_rcti_init(&azrct, az.x1, az.x2, az.y1, az.y2);

    if (BLI_rcti_isect(&region->runtime->drawrct, &azrct, nullptr)) {
      if (az.type == AZONE_AREA) {
        area_draw_azone(area, region, &az);
      }
      else if (az.type == AZONE_REGION) {
        if (az.region && !(az.region->flag & RGN_FLAG_POLL_FAILED)) {
          /* only display tab or icons when the region is hidden */
          if (az.region->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL)) {
            region_draw_azone_tab_arrow(area, region, &az);
          }
        }
      }
      else if (az.type == AZONE_FULLSCREEN) {
        if (az.alpha > 0.0f) {
          area_draw_azone_fullscreen(az.x1, az.y1, az.x2, az.y2, az.alpha);
        }
      }
    }
    if (!IS_EQF(az.alpha, 0.0f) && ELEM(az.type, AZONE_FULLSCREEN, AZONE_REGION_SCROLL)) {
      area_azone_tag_update(area);
    }
  }

  GPU_matrix_pop();

  GPU_blend(GPU_BLEND_NONE);
}

static void region_draw_status_text(ScrArea * /*area*/, ARegion *region)
{
  float header_color[4];
  ui::theme::get_color_4fv(TH_HEADER, header_color);

  /* Clear the region from the buffer. */
  GPU_clear_color(0.0f, 0.0f, 0.0f, 0.0f);

  /* Fill with header color when the region is not overlapped. */
  if (!region->overlap) {
    const rctf rect = {0.0f, float(region->winx), 0.0f, float(region->winy)};
    ui::draw_roundbox_3fv_alpha(&rect, true, 0.0f, header_color, 1.0f);
  }

  const int fontid = BLF_set_default();
  float x = 12.0f * UI_SCALE_FAC;
  const float y = 0.4f * UI_UNIT_Y;
  const float width = BLF_width(fontid, region->runtime->headerstr, BLF_DRAW_STR_DUMMY_MAX);
  GPU_blend(GPU_BLEND_ALPHA);

  /* Center the text horizontally. */
  x = (region->winx - width) / 2.0f;
  const float pad = 5.0f * UI_SCALE_FAC;
  const float x1 = x - pad;
  const float x2 = x + width + pad;
  const float y1 = 3.0f * UI_SCALE_FAC;
  const float y2 = region->winy - (4.0f * UI_SCALE_FAC);
  /* Ensure header_color is not too transparent. */
  header_color[3] = std::max(header_color[3], 0.6f);
  if (region->overlap) {
    /* Draw a background behind the text for extra contrast. */
    draw_roundbox_corner_set(ui::CNR_ALL);
    const rctf rect = {x1, x2, y1, y2};
    ui::draw_roundbox_4fv(&rect, true, 4.0f * UI_SCALE_FAC, header_color);
  }

  ui::theme::font_theme_color_set(fontid, TH_TEXT);
  BLF_position(fontid, x, y, 0.0f);
  BLF_draw(fontid, region->runtime->headerstr, BLF_DRAW_STR_DUMMY_MAX);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Message Bus Notify & Subscribe
 * \{ */

void ED_region_do_msg_notify_tag_redraw(
    /* Follow wmMsgNotifyFn spec */
    bContext * /*C*/,
    wmMsgSubscribeKey * /*msg_key*/,
    wmMsgSubscribeValue *msg_val)
{
  ARegion *region = static_cast<ARegion *>(msg_val->owner);
  ED_region_tag_redraw(region);

  /* This avoids _many_ situations where header/properties control display settings.
   * the common case is space properties in the header */
  if (ELEM(region->regiontype, RGN_TYPE_HEADER, RGN_TYPE_TOOL_HEADER, RGN_TYPE_UI)) {
    while (region && region->prev) {
      region = region->prev;
    }
    for (; region; region = region->next) {
      if (ELEM(region->regiontype, RGN_TYPE_WINDOW, RGN_TYPE_CHANNELS)) {
        ED_region_tag_redraw(region);
      }
    }
  }
}

void ED_area_do_msg_notify_tag_refresh(
    /* Follow wmMsgNotifyFn spec */
    bContext * /*C*/,
    wmMsgSubscribeKey * /*msg_key*/,
    wmMsgSubscribeValue *msg_val)
{
  ScrArea *area = static_cast<ScrArea *>(msg_val->user_data);
  ED_area_tag_refresh(area);
}

void ED_area_do_mgs_subscribe_for_tool_header(const wmRegionMessageSubscribeParams *params)
{
  wmMsgBus *mbus = params->message_bus;
  WorkSpace *workspace = params->workspace;
  ARegion *region = params->region;

  BLI_assert(region->regiontype == RGN_TYPE_TOOL_HEADER);
  wmMsgSubscribeValue msg_sub_value_region_tag_redraw{};
  msg_sub_value_region_tag_redraw.owner = region;
  msg_sub_value_region_tag_redraw.user_data = region;
  msg_sub_value_region_tag_redraw.notify = ED_region_do_msg_notify_tag_redraw;
  WM_msg_subscribe_rna_prop(
      mbus, &workspace->id, workspace, WorkSpace, tools, &msg_sub_value_region_tag_redraw);
}

void ED_area_do_mgs_subscribe_for_tool_ui(const wmRegionMessageSubscribeParams *params)
{
  wmMsgBus *mbus = params->message_bus;
  WorkSpace *workspace = params->workspace;
  ARegion *region = params->region;

  BLI_assert(region->regiontype == RGN_TYPE_UI);
  const char *panel_category_tool = "Tool";
  const char *category = ui::panel_category_active_get(region, false);

  bool update_region = false;
  if (category && STREQ(category, panel_category_tool)) {
    update_region = true;
  }
  else {
    /* Check if a tool category panel is pinned and visible in another category. */
    for (Panel &panel : region->panels) {
      if (ui::panel_is_active(&panel) && panel.flag & PNL_PIN &&
          STREQ(panel.type->category, panel_category_tool))
      {
        update_region = true;
        break;
      }
    }
  }

  if (update_region) {
    wmMsgSubscribeValue msg_sub_value_region_tag_redraw{};
    msg_sub_value_region_tag_redraw.owner = region;
    msg_sub_value_region_tag_redraw.user_data = region;
    msg_sub_value_region_tag_redraw.notify = ED_region_do_msg_notify_tag_redraw;
    WM_msg_subscribe_rna_prop(
        mbus, &workspace->id, workspace, WorkSpace, tools, &msg_sub_value_region_tag_redraw);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Layout & Draw
 * \{ */

/**
 * Although there's no general support for minimizing areas, the status-bar can
 * be snapped to be only a few pixels high. A few pixels rather than 0 so it
 * can be un-minimized again. We consider it pseudo-minimized and don't draw
 * it then.
 */
static bool area_is_pseudo_minimized(const ScrArea *area)
{
  return (area->winx < 3) || (area->winy < 3);
}

void ED_region_do_layout(bContext *C, ARegion *region)
{
  /* This is optional, only needed for dynamically sized regions. */
  ScrArea *area = CTX_wm_area(C);
  ARegionType *at = region->runtime->type;

  if (!at->layout) {
    return;
  }

  if (at->do_lock || (area && area_is_pseudo_minimized(area))) {
    return;
  }

  region->runtime->do_draw |= RGN_DRAWING;

  ui::theme::theme_set(area ? area->spacetype : 0, at->regionid);
  at->layout(C, region);
}

void ED_region_do_draw(bContext *C, ARegion *region)
{
  wmWindow *win = CTX_wm_window(C);
  ScrArea *area = CTX_wm_area(C);
  ARegionType *at = region->runtime->type;

  /* see BKE_spacedata_draw_locks() */
  if (at->do_lock) {
    return;
  }

  region->runtime->do_draw |= RGN_DRAWING;

  /* Set viewport, scissor, ortho and region->runtime->drawrct. */
  wmPartialViewport(&region->runtime->drawrct, &region->winrct, &region->runtime->drawrct);

  wmOrtho2_region_pixelspace(region);

  ui::theme::theme_set(area ? area->spacetype : 0, at->regionid);

  if (area && area_is_pseudo_minimized(area)) {
    ui::theme::frame_buffer_clear(TH_EDITOR_BORDER);
    return;
  }
  /* optional header info instead? */
  if (region->runtime->headerstr) {
    region_draw_status_text(area, region);
  }
  else if (at->draw) {
    at->draw(C, region);
  }

#ifdef WITH_INPUT_IME
  /* Evaluated by the refresh below, reused by the preview so `cursor_ime` runs once per draw. */
  ARegionIMECursor ime_cursor;
  bool ime_cursor_is_set = false;

  /* Manage the IME candidate window for the active region based on `cursor_ime`,
   * see #ARegionIMECursorState for how each result is handled.
   * Deferred during animation playback, keeping `do_ime` set for when it stops. */
  if (at->cursor_ime && region->runtime->do_ime) {
    const bScreen *screen = WM_window_get_active_screen(win);
    if (!screen->animtimer && !screen->scrubbing && region == screen->active_region) {
      ime_cursor_is_set = WM_window_IME_region_refresh(win, area, region, true, &ime_cursor);
      region->runtime->do_ime = false;
    }
  }
#endif

  /* XXX test: add convention to end regions always in pixel space,
   * for drawing of borders/gestures etc */
  ED_region_pixelspace(region);

  /* Remove sRGB override by rebinding the framebuffer. */
  gpu::FrameBuffer *fb = GPU_framebuffer_active_get();
  GPU_framebuffer_bind(fb);

#ifdef WITH_INPUT_IME
  /* Draw over the region contents, using the pixel space set up above.
   * Skipped whenever the refresh above was, e.g. during animation playback. */
  if (ime_cursor_is_set) {
    ed::ime::region_overlay_draw(win, region, U.pixelsize, ime_cursor);
  }
#endif

  ED_region_draw_cb_draw(C, region, REGION_DRAW_POST_PIXEL);

  region_draw_azones(area, region);

  /* for debugging unneeded area redraws and partial redraw */
  if (G.debug_value == 888) {
    GPU_blend(GPU_BLEND_ALPHA);
    GPUVertFormat *format = immVertexFormat();
    uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    RandomNumberGenerator rng = RandomNumberGenerator::from_random_seed();
    immUniformColor4f(rng.get_float(), rng.get_float(), rng.get_float(), 0.1f);
    immRectf(pos,
             region->runtime->drawrct.xmin - region->winrct.xmin,
             region->runtime->drawrct.ymin - region->winrct.ymin,
             region->runtime->drawrct.xmax - region->winrct.xmin,
             region->runtime->drawrct.ymax - region->winrct.ymin);
    immUnbindProgram();
    GPU_blend(GPU_BLEND_NONE);
  }

  region->runtime->drawrct = rcti{};

  ui::blocklist_free_inactive(C, region);

  if (area) {
    const bScreen *screen = WM_window_get_active_screen(win);

    /* Only region gradient for Top Bar. */
    if ((screen->state != SCREENFULL) && area->spacetype == SPACE_TOPBAR &&
        region->regiontype == RGN_TYPE_HEADER)
    {
      region_draw_gradient(region);
    }
    else if ((region->regiontype == RGN_TYPE_WINDOW) && (region->alignment == RGN_ALIGN_QSPLIT)) {

      /* draw separating lines between the quad views */

      float color[4] = {0.0f, 0.0f, 0.0f, 0.8f};
      ui::theme::get_color_3fv(TH_EDITOR_BORDER, color);
      GPUVertFormat *format = immVertexFormat();
      uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
      immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
      immUniformColor4fv(color);
      GPU_line_width(1.0f);
      imm_draw_box_wire_2d(pos,
                           0,
                           0,
                           region->winrct.xmax - region->winrct.xmin + 1,
                           region->winrct.ymax - region->winrct.ymin + 1);
      immUnbindProgram();
    }
  }

  /* We may want to detach message-subscriptions from drawing. */
  {
    WorkSpace *workspace = CTX_wm_workspace(C);
    wmWindowManager *wm = CTX_wm_manager(C);
    bScreen *screen = WM_window_get_active_screen(win);
    Scene *scene = CTX_data_scene(C);
    wmMsgBus *mbus = wm->runtime->message_bus;
    WM_msgbus_clear_by_owner(mbus, region);

    /* Cheat, always subscribe to this space type properties.
     *
     * This covers most cases and avoids copy-paste similar code for each space type.
     */
    if (ELEM(region->regiontype, RGN_TYPE_WINDOW, RGN_TYPE_CHANNELS, RGN_TYPE_UI, RGN_TYPE_TOOLS))
    {
      SpaceLink *sl = area->spacedata.first_as<SpaceLink>();

      PointerRNA ptr = RNA_pointer_create_discrete(&screen->id, RNA_Space, sl);

      /* All properties for this space type. */
      wmMsgSubscribeValue msg_sub_value_region_tag_redraw{};
      msg_sub_value_region_tag_redraw.owner = region;
      msg_sub_value_region_tag_redraw.user_data = region;
      msg_sub_value_region_tag_redraw.notify = ED_region_do_msg_notify_tag_redraw;
      WM_msg_subscribe_rna(mbus, &ptr, nullptr, &msg_sub_value_region_tag_redraw, __func__);
    }

    wmRegionMessageSubscribeParams message_subscribe_params{};
    message_subscribe_params.context = C;
    message_subscribe_params.message_bus = mbus;
    message_subscribe_params.workspace = workspace;
    message_subscribe_params.scene = scene;
    message_subscribe_params.screen = screen;
    message_subscribe_params.area = area;
    message_subscribe_params.region = region;
    ED_region_message_subscribe(&message_subscribe_params);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Redraw & Refresh Tagging
 * \{ */

/* Maybe silly, but let's try for now to keep these tags protected. */

void ED_region_tag_redraw(ARegion *region)
{
  /* don't tag redraw while drawing, it shouldn't happen normally
   * but python scripts can cause this to happen indirectly */
  if (region && !(region->runtime->do_draw & RGN_DRAWING)) {
    /* zero region means full region redraw */
    region->runtime->do_draw &= ~(RGN_DRAW_PARTIAL | RGN_DRAW_NO_REBUILD |
                                  RGN_DRAW_EDITOR_OVERLAYS);
    region->runtime->do_draw |= RGN_DRAW;
    /* Also refresh the IME cursor position on the next draw. */
    region->runtime->do_ime = true;
    region->runtime->drawrct = rcti{};
  }
}

void ED_region_activate_rna_prop(bContext *C,
                                 ARegion *region,
                                 const void *data,
                                 StringRefNull prop_name)
{
  /* Try first to open the button, otherwise try after region redraw. */
  if (!(region->runtime->do_draw & (RGN_DRAW | RGN_DRAWING)) &&
      ui::textbutton_activate_rna(C, region, data, prop_name.data()))
  {
    return;
  }
  region->runtime->post_block_layout_fns.append(
      [data, prop_name = std::string(prop_name), found = false](const bContext &C,
                                                                ui::Block &block) mutable {
        ARegion *region = CTX_wm_region(&C);
        found = found || ui::textbutton_activate_rna(&C, region, data, prop_name.c_str(), block);
      });

  if (region->flag & RGN_FLAG_HIDDEN) {
    ED_region_toggle_hidden(C, region);
  }
  ED_region_tag_redraw(region);
}

void ED_region_tag_redraw_cursor(ARegion *region)
{
  if (region) {
    region->runtime->do_draw_paintcursor = RGN_DRAW;
  }
}

void ED_region_tag_redraw_no_rebuild(ARegion *region)
{
  if (region && !(region->runtime->do_draw & (RGN_DRAWING | RGN_DRAW))) {
    region->runtime->do_draw &= ~(RGN_DRAW_PARTIAL | RGN_DRAW_EDITOR_OVERLAYS);
    region->runtime->do_draw |= RGN_DRAW_NO_REBUILD;
    /* Also refresh the IME cursor position on the next draw. */
    region->runtime->do_ime = true;
    region->runtime->drawrct = rcti{};
  }
}

void ED_region_tag_refresh_ui(ARegion *region)
{
  if (region) {
    region->runtime->do_draw |= RGN_REFRESH_UI;
  }
}

void ED_region_tag_redraw_editor_overlays(ARegion *region)
{
  if (region && !(region->runtime->do_draw & (RGN_DRAWING | RGN_DRAW))) {
    if (region->runtime->do_draw & RGN_DRAW_PARTIAL) {
      ED_region_tag_redraw(region);
    }
    else {
      region->runtime->do_draw |= RGN_DRAW_EDITOR_OVERLAYS;
    }
  }
}

void ED_region_tag_redraw_partial(ARegion *region, const rcti *rct, bool rebuild)
{
  if (region && !(region->runtime->do_draw & RGN_DRAWING)) {
    if (region->runtime->do_draw & RGN_DRAW_PARTIAL) {
      /* Partial redraw already set, expand region. */
      BLI_rcti_union(&region->runtime->drawrct, rct);
      if (rebuild) {
        region->runtime->do_draw &= ~RGN_DRAW_NO_REBUILD;
      }
    }
    else if (region->runtime->do_draw & (RGN_DRAW | RGN_DRAW_NO_REBUILD)) {
      /* Full redraw already requested. */
      if (rebuild) {
        region->runtime->do_draw &= ~RGN_DRAW_NO_REBUILD;
      }
    }
    else {
      /* No redraw set yet, set partial region. */
      region->runtime->drawrct = *rct;
      region->runtime->do_draw |= RGN_DRAW_PARTIAL;
      if (!rebuild) {
        region->runtime->do_draw |= RGN_DRAW_NO_REBUILD;
      }
    }
  }
}

void ED_area_tag_redraw(ScrArea *area)
{
  if (area) {
    for (ARegion &region : area->regionbase) {
      ED_region_tag_redraw(&region);
    }
  }
}

void ED_area_tag_redraw_no_rebuild(ScrArea *area)
{
  if (area) {
    for (ARegion &region : area->regionbase) {
      ED_region_tag_redraw_no_rebuild(&region);
    }
  }
}

void ED_area_tag_redraw_regiontype(ScrArea *area, int regiontype)
{
  if (area) {
    for (ARegion &region : area->regionbase) {
      if (region.regiontype == regiontype) {
        ED_region_tag_redraw(&region);
      }
    }
  }
}

void ED_area_tag_refresh(ScrArea *area)
{
  if (area) {
    area->do_refresh = true;
  }
}

void ED_area_tag_region_size_update(ScrArea *area, ARegion *changed_region)
{
  if (!area || (area->flag & AREA_FLAG_REGION_SIZE_UPDATE)) {
    return;
  }

  area->flag |= AREA_FLAG_REGION_SIZE_UPDATE;

  /* Floating regions don't affect other regions, so the following can be skipped. */
  if (changed_region->alignment == RGN_ALIGN_FLOAT) {
    return;
  }

  /* Tag the following regions for redraw, since the size change of this region may affect the
   * available space for them. */
  for (ARegion *following_region = changed_region->next; following_region;
       following_region = following_region->next)
  {
    /* Overlapping and non-overlapping regions don't affect each others space. So layout changes
     * of one don't require redrawing the other. */
    if (changed_region->overlap != following_region->overlap) {
      continue;
    }
    /* Floating regions don't affect space of other regions. */
    if (following_region->alignment == RGN_ALIGN_FLOAT) {
      continue;
    }
    ED_region_tag_redraw(following_region);
  }
}

void ED_area_hud_region_set_padding_flag(ScrArea *area,
                                         ARegion *changed_region,
                                         const bool set_padding)
{
  ARegion *hud_region = BKE_area_find_region_type(area, RGN_TYPE_HUD);
  if (hud_region == nullptr) {
    return;
  }

  if (set_padding != bool(hud_region->runtime->flag & bke::ARegionRuntimeFlag::HUD_PADDING)) {
    SET_FLAG_FROM_TEST(
        hud_region->runtime->flag, set_padding, bke::ARegionRuntimeFlag::HUD_PADDING);
    ED_area_tag_region_size_update(area, changed_region);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Size & Search Filter
 * \{ */

int ED_area_max_regionsize(const ScrArea *area, const ARegion *scale_region, const AZEdge edge)
{
  int dist;

  /* regions in regions. */
  if (scale_region->alignment & RGN_SPLIT_PREV) {
    const int align = RGN_ALIGN_ENUM_FROM_MASK(scale_region->alignment);

    if (ELEM(align, RGN_ALIGN_TOP, RGN_ALIGN_BOTTOM)) {
      ARegion *region = scale_region->prev;
      dist = region->winy + scale_region->winy - U.pixelsize;
    }
    else /* if (ELEM(align, RGN_ALIGN_LEFT, RGN_ALIGN_RIGHT)) */ {
      ARegion *region = scale_region->prev;
      dist = region->winx + scale_region->winx - U.pixelsize;
    }
  }
  else {
    if (ELEM(edge, AE_RIGHT_TO_TOPLEFT, AE_LEFT_TO_TOPRIGHT)) {
      dist = BLI_rcti_size_x(&area->totrct);
    }
    else { /* AE_BOTTOM_TO_TOPLEFT, AE_TOP_TO_BOTTOMRIGHT */
      dist = BLI_rcti_size_y(&area->totrct);
    }

    /* Subtract the width of regions on opposite side
     * prevents dragging regions into other opposite regions. */
    for (ARegion &region : area->regionbase) {
      if (&region == scale_region) {
        continue;
      }

      if (scale_region->alignment == RGN_ALIGN_LEFT && region.alignment == RGN_ALIGN_RIGHT) {
        dist -= region.winx;
      }
      else if (scale_region->alignment == RGN_ALIGN_RIGHT && region.alignment == RGN_ALIGN_LEFT) {
        dist -= region.winx;
      }
      else if (scale_region->alignment == RGN_ALIGN_TOP &&
               (region.alignment == RGN_ALIGN_BOTTOM || ELEM(region.regiontype,
                                                             RGN_TYPE_HEADER,
                                                             RGN_TYPE_TOOL_HEADER,
                                                             RGN_TYPE_FOOTER,
                                                             RGN_TYPE_ASSET_SHELF_HEADER)))
      {
        dist -= region.winy;
      }
      else if (scale_region->alignment == RGN_ALIGN_BOTTOM &&
               (region.alignment == RGN_ALIGN_TOP || ELEM(region.regiontype,
                                                          RGN_TYPE_HEADER,
                                                          RGN_TYPE_TOOL_HEADER,
                                                          RGN_TYPE_FOOTER,
                                                          RGN_TYPE_ASSET_SHELF_HEADER)))
      {
        dist -= region.winy;
      }
    }
  }

  dist /= UI_SCALE_FAC;
  return dist;
}

const char *ED_area_region_search_filter_get(const ScrArea *area, const ARegion *region)
{
  if (BKE_regiontype_uses_panel_categories_search(region->runtime->type)) {
    return region->runtime->search_filter.c_str();
  }
  if (area->spacetype == SPACE_PROPERTIES) {
    SpaceProperties *sbuts = area->spacedata.first_as<SpaceProperties>();
    if (region->regiontype == RGN_TYPE_WINDOW) {
      return ED_buttons_search_string_get(sbuts);
    }
  }
  else if (area->spacetype == SPACE_USERPREF) {
    SpaceUserPref *sprefs = area->spacedata.first_as<SpaceUserPref>();
    if (region->regiontype == RGN_TYPE_WINDOW) {
      return ED_userpref_search_string_get(sprefs);
    }
  }

  return nullptr;
}

void ED_region_search_filter_update(const ScrArea *area, ARegion *region)
{
  region->flag |= RGN_FLAG_SEARCH_FILTER_UPDATE;

  const char *search_filter = ED_area_region_search_filter_get(area, region);
  SET_FLAG_FROM_TEST(region->flag,
                     (BKE_regiontype_uses_panel_categories_search(region->runtime->type) ||
                      region->regiontype == RGN_TYPE_WINDOW) &&
                         search_filter && search_filter[0] != '\0',
                     RGN_FLAG_SEARCH_FILTER_ACTIVE);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Workspace Status Helpers
 * \{ */

void ED_area_status_text(ScrArea *area, const char *str)
{
  /* happens when running transform operators in background mode */
  if (area == nullptr) {
    return;
  }

  ARegion *ar = nullptr;

  for (ARegion &region : area->regionbase) {
    if (region.regiontype == RGN_TYPE_HEADER && region.runtime->visible) {
      ar = &region;
    }
    else if (region.regiontype == RGN_TYPE_TOOL_HEADER && region.runtime->visible) {
      /* Prefer tool header when we also have a header. */
      ar = &region;
      break;
    }
  }

  if (ar) {
    if (str) {
      if (ar->runtime->headerstr == nullptr) {
        ar->runtime->headerstr = MEM_new_array_uninitialized<char>(UI_MAX_DRAW_STR, "headerprint");
      }
      BLI_strncpy_utf8(ar->runtime->headerstr, str, UI_MAX_DRAW_STR);
      BLI_str_rstrip(ar->runtime->headerstr);
    }
    else {
      MEM_SAFE_DELETE(ar->runtime->headerstr);
    }
    ED_region_tag_redraw(ar);
  }
}

static void ed_workspace_status_item(WorkSpace *workspace,
                                     std::string text,
                                     const int icon,
                                     const float space_factor = 0.0f,
                                     const bool inverted = false)
{
  /* Can be nullptr when running operators in background mode. */
  if (workspace == nullptr) {
    return;
  }

  bke::WorkSpaceStatusItem item;
  item.text = std::move(text);
  item.icon = icon;
  item.space_factor = space_factor;
  item.inverted = inverted;
  workspace->runtime->status.append(std::move(item));
}

static void ed_workspace_status_space(WorkSpace *workspace, const float space_factor)
{
  ed_workspace_status_item(workspace, {}, ICON_NONE, space_factor);
}

WorkspaceStatus::WorkspaceStatus(bContext *C)
{
  workspace_ = CTX_wm_workspace(C);
  wm_ = CTX_wm_manager(C);
  if (workspace_) {
    BKE_workspace_status_clear(workspace_);
  }
  ED_area_tag_redraw(WM_window_status_area_find(CTX_wm_window(C), CTX_wm_screen(C)));
}

static constexpr float STATUS_BEFORE_TEXT = 0.17f;
static constexpr float STATUS_AFTER_TEXT = 0.90f;
static constexpr float STATUS_MOUSE_ICON_PAD = -0.68f;

static void ed_workspace_status_text_item(WorkSpace *workspace, std::string text)
{
  if (!text.empty()) {
    ed_workspace_status_space(workspace, STATUS_BEFORE_TEXT);
    ed_workspace_status_item(workspace, std::move(text), ICON_NONE);
    ed_workspace_status_space(workspace, STATUS_AFTER_TEXT);
  }
}

static void ed_workspace_status_icon_item(WorkSpace *workspace,
                                          const int icon,
                                          const bool inverted = false)
{
  if (icon) {
    ed_workspace_status_item(workspace, {}, icon, 0.0f, inverted);
    if (icon >= ICON_MOUSE_LMB && icon <= ICON_MOUSE_MMB_SCROLL) {
      /* Negative space after narrow mice icons. */
      ed_workspace_status_space(workspace, STATUS_MOUSE_ICON_PAD);
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Workspace Status Public API
 * \{ */

void WorkspaceStatus::item(std::string text, const int icon1, const int icon2)
{
  ed_workspace_status_icon_item(workspace_, icon1);
  ed_workspace_status_icon_item(workspace_, icon2);
  ed_workspace_status_text_item(workspace_, std::move(text));
}

void WorkspaceStatus::separator(float factor)
{
  ed_workspace_status_space(workspace_, factor);
}

void WorkspaceStatus::range(std::string text, const int icon1, const int icon2)
{
  ed_workspace_status_item(workspace_, {}, icon1);
  ed_workspace_status_item(workspace_, "-", ICON_NONE);
  ed_workspace_status_space(workspace_, -0.5f);
  ed_workspace_status_item(workspace_, {}, icon2);
  ed_workspace_status_text_item(workspace_, std::move(text));
}

void WorkspaceStatus::item_bool(std::string text,
                                const bool inverted,
                                const int icon1,
                                const int icon2)
{
  ed_workspace_status_icon_item(workspace_, icon1, inverted);
  ed_workspace_status_icon_item(workspace_, icon2, inverted);
  ed_workspace_status_text_item(workspace_, std::move(text));
}

void WorkspaceStatus::opmodal(std::string text,
                              const wmOperatorType *ot,
                              const int propvalue,
                              const bool inverted)
{
  const wmKeyMap *keymap = WM_keymap_active(wm_, ot->modalkeymap);
  if (keymap == nullptr) {
    return;
  }
  this->modal_keymap(std::move(text), *keymap, propvalue, inverted);
}

void WorkspaceStatus::modal_keymap(std::string text,
                                   const wmKeyMap &keymap,
                                   const int propvalue,
                                   const bool inverted)
{
  const wmKeyMapItem *kmi = WM_modalkeymap_find_propvalue(&keymap, propvalue);
  if (kmi == nullptr) {
    return;
  }

#ifdef WITH_HEADLESS
  int icon = 0;
#else
  int icon = ui::icon_from_event_type(kmi->type, kmi->val);
#endif
  if (kmi->shift == KM_MOD_HELD) {
    ed_workspace_status_item(workspace_, {}, ICON_EVENT_SHIFT, 0.0f, inverted);
  }
  if (kmi->ctrl == KM_MOD_HELD) {
    ed_workspace_status_item(workspace_, {}, ICON_EVENT_CTRL, 0.0f, inverted);
  }
  if (kmi->alt == KM_MOD_HELD) {
    ed_workspace_status_item(workspace_, {}, ICON_EVENT_ALT, 0.0f, inverted);
  }
  if (kmi->oskey == KM_MOD_HELD) {
    ed_workspace_status_item(workspace_, {}, ICON_EVENT_OS, 0.0f, inverted);
  }
  if (!ELEM(kmi->hyper, KM_NOTHING, KM_ANY)) {
    ed_workspace_status_item(workspace_, {}, ICON_EVENT_HYPER, 0.0f, inverted);
  }
  ed_workspace_status_icon_item(workspace_, icon, inverted);
  ed_workspace_status_text_item(workspace_, std::move(text));
}

void ED_workspace_status_text(bContext *C, const char *str)
{
  WorkspaceStatus status(C);
  status.item(str ? str : "", ICON_NONE);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Action Zone Initialization
 * \{ */

static void area_azone_init(const wmWindow *win, const bScreen *screen, ScrArea *area)
{
  /* reinitialize entirely, regions and full-screen add azones too */
  area->actionzones.free_no_destruct();

  if (screen->state != SCREENNORMAL) {
    return;
  }

  if (U.window_management_mode == USER_WM_UNITY) {
    return;
  }

  if (U.app_flag & USER_APP_LOCK_CORNER_SPLIT) {
    return;
  }

  if (ED_area_is_global(area)) {
    return;
  }

  if (screen->temp) {
    return;
  }

  /* Use a taller zone on the left side, the height of
   * the header, to make them easier to hit. The others
   * on the right are shorter to not interfere with
   * scroll bars. */

  const float coords[4][4] = {
      /* Bottom-left. */
      {area->totrct.xmin - U.pixelsize,
       area->totrct.ymin - U.pixelsize,
       area->totrct.xmin + UI_AZONESPOTW_LEFT,
       float(area->totrct.ymin + ED_area_headersize())},
      /* Bottom-right. */
      {area->totrct.xmax - UI_AZONESPOTW_RIGHT,
       area->totrct.ymin - U.pixelsize,
       area->totrct.xmax + U.pixelsize,
       area->totrct.ymin + UI_AZONESPOTH},
      /* Top-left. */
      {area->totrct.xmin - U.pixelsize,
       float(area->totrct.ymax - ED_area_headersize()),
       area->totrct.xmin + UI_AZONESPOTW_LEFT,
       area->totrct.ymax + U.pixelsize},
      /* Top-right. */
      {area->totrct.xmax - UI_AZONESPOTW_RIGHT,
       area->totrct.ymax - UI_AZONESPOTH,
       area->totrct.xmax + U.pixelsize,
       area->totrct.ymax + U.pixelsize},
  };

  for (int i = 0; i < 4; i++) {
    /* can't click on bottom corners on OS X, already used for resizing */
#ifdef __APPLE__
    if (!WM_window_is_fullscreen(win) &&
        ((coords[i][0] == 0 && coords[i][1] == 0) ||
         (coords[i][0] == WM_window_native_pixel_x(win) && coords[i][1] == 0)))
    {
      continue;
    }
#else
    (void)win;
#endif

    /* set area action zones */
    AZone *az = MEM_new<AZone>("actionzone");
    BLI_addtail(&(area->actionzones), az);
    az->type = AZONE_AREA;
    az->x1 = coords[i][0];
    az->y1 = coords[i][1];
    az->x2 = coords[i][2];
    az->y2 = coords[i][3];
    BLI_rcti_init(&az->rect, az->x1, az->x2, az->y1, az->y2);
  }
}

static void fullscreen_azone_init(ScrArea *area, ARegion *region)
{
  if (U.window_management_mode == USER_WM_UNITY) {
    return;
  }
  if (ED_area_is_global(area) || !ELEM(region->regiontype, RGN_TYPE_WINDOW, RGN_TYPE_PREVIEW)) {
    return;
  }

  AZone *az = MEM_new<AZone>("fullscreen action zone");
  BLI_addtail(&(area->actionzones), az);
  az->type = AZONE_FULLSCREEN;
  az->region = region;
  az->alpha = 0.0f;

  if (U.uiflag2 & USER_REGION_OVERLAP) {
    const rcti *rect_visible = ED_region_visible_rect(region);
    az->x2 = region->winrct.xmin + rect_visible->xmax;
    az->y2 = region->winrct.ymin + rect_visible->ymax;
  }
  else {
    az->x2 = region->winrct.xmax;
    az->y2 = region->winrct.ymax;
  }
  az->x1 = az->x2 - AZONEFADEOUT;
  az->y1 = az->y2 - AZONEFADEOUT;

  BLI_rcti_init(&az->rect, az->x1, az->x2, az->y1, az->y2);
}

static void quadview_azone_init(ScrArea *area, ARegion *region)
{
  AZone *az = MEM_new_zeroed<AZone>("Quad View action zone");
  BLI_addtail(&(area->actionzones), az);
  az->type = AZONE_REGION_QUAD;
  az->region = region;
  const int half_line = int(floor(U.pixelsize / 2.0f));
  const int padding = int((UI_SCALE_FAC + U.pixelsize) * 2.0f) + half_line;
  az->x1 = region->winrct.xmax - padding + 1;
  az->y1 = region->winrct.ymax - padding + 1;
  az->x2 = region->winrct.xmax + padding + 1;
  az->y2 = region->winrct.ymax + padding + 1;
  BLI_rcti_init(&az->rect, az->x1, az->x2, az->y1, az->y2);
}

/**
 * Return true if the background color alpha is close to fully transparent. That is, a value of
 * less than 50 on a [0-255] scale (rather arbitrary threshold). Assumes the region uses #TH_BACK
 * for its background.
 */
static bool region_background_is_transparent(const ScrArea *area, const ARegion *region)
{
  /* Ensure the right theme is active, may not be the case on startup, for example. */
  ui::theme::bThemeState theme_state;
  ui::theme::theme_store(&theme_state);
  ui::theme::theme_set(area->spacetype, region->regiontype);

  uchar back[4];
  ui::theme::get_color_4ubv(TH_BACK, back);

  ui::theme::theme_restore(&theme_state);

  return back[3] < 50;
}

static void region_azone_edge(const ScrArea *area, AZone *az, const ARegion *region)
{
  /* Narrow regions like headers need a smaller hit-space that
   * does not interfere with content. */
  const bool is_narrow = RGN_TYPE_IS_HEADER_ANY(region->regiontype);
  const bool transparent = !is_narrow && region->overlap &&
                           region_background_is_transparent(area, region);

  /* Only scale the padding inside the region, not outside. */
  const float aspect = BLI_rctf_size_y(&region->v2d.cur) /
                       (BLI_rcti_size_y(&region->v2d.mask) + 1);

  /* Different padding inside and outside the region. */
  const int pad_out = (is_narrow ? 2.0f : 3.0f) * UI_SCALE_FAC;
  const int pad_in = (is_narrow ? 1.0f : (transparent ? 8.0f : 4.0f)) * UI_SCALE_FAC / aspect;

  switch (az->edge) {
    case AE_TOP_TO_BOTTOMRIGHT:
      az->x1 = region->winrct.xmin;
      az->y1 = region->winrct.ymax + pad_out;
      az->x2 = region->winrct.xmax;
      az->y2 = region->winrct.ymax - pad_in;
      break;
    case AE_BOTTOM_TO_TOPLEFT:
      az->x1 = region->winrct.xmin;
      az->y1 = region->winrct.ymin + pad_out;
      az->x2 = region->winrct.xmax;
      az->y2 = region->winrct.ymin - pad_in;
      break;
    case AE_LEFT_TO_TOPRIGHT:
      az->x1 = region->winrct.xmin - pad_out;
      az->y1 = region->winrct.ymin;
      az->x2 = region->winrct.xmin + pad_in;
      az->y2 = region->winrct.ymax;
      break;
    case AE_RIGHT_TO_TOPLEFT:
      az->x1 = region->winrct.xmax - pad_in;
      az->y1 = region->winrct.ymin;
      az->x2 = region->winrct.xmax + pad_out;
      az->y2 = region->winrct.ymax;
      break;
  }
  BLI_rcti_init(&az->rect, az->x1, az->x2, az->y1, az->y2);
}

/* region already made zero sized, in shape of edge */
static void region_azone_tab_plus(ScrArea *area, AZone *az, ARegion *region)
{
  float edge_offset = 1.0f;
  const float tab_size_x = 1.0f * U.widget_unit;
  const float tab_size_y = 0.5f * U.widget_unit;

  switch (az->edge) {
    case AE_TOP_TO_BOTTOMRIGHT: {
      int add = (region->winrct.ymax == area->totrct.ymin) ? 1 : 0;
      az->x1 = region->winrct.xmax - ((edge_offset + 1.0f) * tab_size_x);
      az->y1 = region->winrct.ymax - U.pixelsize;
      az->x2 = region->winrct.xmax - (edge_offset * tab_size_x);
      az->y2 = region->winrct.ymax - add + tab_size_y;
      break;
    }
    case AE_BOTTOM_TO_TOPLEFT:
      az->x1 = region->winrct.xmax - ((edge_offset + 1.0f) * tab_size_x);
      az->y1 = region->winrct.ymin - tab_size_y;
      az->x2 = region->winrct.xmax - (edge_offset * tab_size_x);
      az->y2 = region->winrct.ymin + U.pixelsize;
      break;
    case AE_LEFT_TO_TOPRIGHT:
      az->x1 = region->winrct.xmin - tab_size_y;
      az->y1 = region->winrct.ymax - ((edge_offset + 1.0f) * tab_size_x);
      az->x2 = region->winrct.xmin + U.pixelsize;
      az->y2 = region->winrct.ymax - (edge_offset * tab_size_x);
      break;
    case AE_RIGHT_TO_TOPLEFT:
      az->x1 = region->winrct.xmax - U.pixelsize;
      az->y1 = region->winrct.ymax - ((edge_offset + 1.0f) * tab_size_x);
      az->x2 = region->winrct.xmax + tab_size_y;
      az->y2 = region->winrct.ymax - (edge_offset * tab_size_x);
      break;
  }
  /* rect needed for mouse pointer test */
  BLI_rcti_init(&az->rect, az->x1, az->x2, az->y1, az->y2);
}

static bool region_azone_edge_poll(const ScrArea *area,
                                   const ARegion *region,
                                   const bool is_fullscreen)
{
  if (ED_area_is_unity_game_view(area)) {
    return false;
  }
  if (region->flag & RGN_FLAG_POLL_FAILED) {
    return false;
  }

  if (area->winy < int(float(ED_area_headersize()) * 1.5f)) {
    return false;
  }

  /* Don't use edge if the region hides with previous region which is now hidden. See #116196. */
  if ((region->alignment & (RGN_SPLIT_PREV | RGN_ALIGN_HIDE_WITH_PREV) && region->prev) &&
      region->prev->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL))
  {
    return false;
  }

  const bool is_hidden = (region->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL));

  if (is_hidden && is_fullscreen) {
    return false;
  }
  if (!is_hidden && ELEM(region->regiontype, RGN_TYPE_HEADER, RGN_TYPE_TOOL_HEADER)) {
    return false;
  }
  if (!is_hidden && region->regiontype == RGN_TYPE_NAV_BAR && area->spacetype == SPACE_PROPERTIES)
  {
    return false;
  }

  if (is_hidden && (U.app_flag & USER_APP_HIDE_REGION_TOGGLE)) {
    return false;
  }

  if (!is_hidden && (U.app_flag & USER_APP_LOCK_EDGE_RESIZE)) {
    return false;
  }

  return true;
}

static void region_azone_edge_init(ScrArea *area,
                                   ARegion *region,
                                   AZEdge edge,
                                   const bool is_fullscreen)
{
  const bool is_hidden = (region->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL));

  if (!region_azone_edge_poll(area, region, is_fullscreen)) {
    return;
  }

  AZone *az = MEM_new<AZone>("actionzone");
  BLI_addtail(&(area->actionzones), az);
  az->type = AZONE_REGION;
  az->region = region;
  az->edge = edge;

  if (is_hidden) {
    region_azone_tab_plus(area, az, region);
  }
  else {
    region_azone_edge(area, az, region);
  }
}

static void region_azone_scrollbar_init(ScrArea *area,
                                        ARegion *region,
                                        AZScrollDirection direction)
{
  AZone *az = MEM_new<AZone>(__func__);

  BLI_addtail(&area->actionzones, az);
  az->type = AZONE_REGION_SCROLL;
  az->region = region;
  az->direction = direction;

  if (direction == AZ_SCROLL_VERT) {
    az->region->v2d.alpha_vert = 0;
  }
  else if (direction == AZ_SCROLL_HOR) {
    az->region->v2d.alpha_hor = 0;
  }

  /* No need to specify rect for scrollbar az. For intersection we'll test against the area around
   * the region's scroller instead, in `area_actionzone_get_rect`. */
}

static void region_azones_scrollbars_init(ScrArea *area, ARegion *region)
{
  const View2D *v2d = &region->v2d;

  if (v2d->scroll & V2D_SCROLL_VERTICAL) {
    region_azone_scrollbar_init(area, region, AZ_SCROLL_VERT);
  }
  if (v2d->scroll & V2D_SCROLL_HORIZONTAL) {
    region_azone_scrollbar_init(area, region, AZ_SCROLL_HOR);
  }
}

static void region_azones_add_edge(ScrArea *area,
                                   ARegion *region,
                                   const int alignment,
                                   const bool is_fullscreen)
{

  /* edge code (t b l r) is along which area edge azone will be drawn */
  if (alignment == RGN_ALIGN_TOP) {
    region_azone_edge_init(area, region, AE_BOTTOM_TO_TOPLEFT, is_fullscreen);
  }
  else if (alignment == RGN_ALIGN_BOTTOM) {
    region_azone_edge_init(area, region, AE_TOP_TO_BOTTOMRIGHT, is_fullscreen);
  }
  else if (alignment == RGN_ALIGN_RIGHT) {
    region_azone_edge_init(area, region, AE_LEFT_TO_TOPRIGHT, is_fullscreen);
  }
  else if (alignment == RGN_ALIGN_LEFT) {
    region_azone_edge_init(area, region, AE_RIGHT_TO_TOPLEFT, is_fullscreen);
  }
}

static void region_azones_add(const bScreen *screen, ScrArea *area, ARegion *region)
{
  const bool is_fullscreen = screen->state == SCREENFULL;

  /* Only display tab or icons when the header region is hidden
   * (not the tool header - they overlap). */
  if (region->regiontype == RGN_TYPE_TOOL_HEADER) {
    return;
  }

  /* Quad View center resizing zone. */
  if (region->alignment == RGN_ALIGN_QSPLIT &&
      region->runtime->quadview_index == bke::ARegionQuadviewIndex::BottomLeft)
  {
    quadview_azone_init(area, region);
  }

  region_azones_add_edge(area, region, RGN_ALIGN_ENUM_FROM_MASK(region->alignment), is_fullscreen);

  /* For a split region also continue the azone edge from the next region if this region is aligned
   * with the next */
  if ((region->alignment & RGN_SPLIT_PREV) && region->prev) {
    region_azones_add_edge(
        area, region, RGN_ALIGN_ENUM_FROM_MASK(region->prev->alignment), is_fullscreen);
  }

  if (is_fullscreen) {
    fullscreen_azone_init(area, region);
  }

  region_azones_scrollbars_init(area, region);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Rect Layout
 * \{ */

/* dir is direction to check, not the splitting edge direction! */
static int rct_fits(const rcti *rect, const eScreenAxis dir_axis, int size)
{
  if (dir_axis == SCREEN_AXIS_H) {
    return BLI_rcti_size_x(rect) + 1 - size;
  }
  /* Vertical. */
  return BLI_rcti_size_y(rect) + 1 - size;
}

/* Only for internal area management functions that act before #ARegionRuntime.visible is
 * updated. */
static bool region_is_hidden(const ARegion *region)
{
  if (region->flag & RGN_FLAG_HIDDEN) {
    return true;
  }
  if (region->alignment & RGN_ALIGN_HIDE_WITH_PREV) {
    return region->prev && (region->prev->flag & RGN_FLAG_HIDDEN);
  }
  return false;
}

/* region should be overlapping */
/* function checks if some overlapping region was defined before - on same place */
static void region_overlap_fix(ScrArea *area, ARegion *region)
{
  /* find overlapping previous region on same place */
  ARegion *region_iter;
  int align1 = 0;
  const int align = RGN_ALIGN_ENUM_FROM_MASK(region->alignment);
  for (region_iter = region->prev; region_iter; region_iter = region_iter->prev) {
    if (region_is_hidden(region_iter)) {
      continue;
    }
    if (region_iter->flag & RGN_FLAG_POLL_FAILED) {
      continue;
    }
    if (!region_iter->overlap || (region_iter->alignment & RGN_SPLIT_PREV)) {
      continue;
    }

    const int align_iter = RGN_ALIGN_ENUM_FROM_MASK(region_iter->alignment);
    if (ELEM(align_iter, RGN_ALIGN_FLOAT)) {
      continue;
    }

    align1 = align_iter;
    if (BLI_rcti_isect(&region_iter->winrct, &region->winrct, nullptr)) {
      if (align1 != align) {
        /* Left overlapping right or vice-versa, forbid this! */
        region->flag |= RGN_FLAG_TOO_SMALL;
        return;
      }
      /* Else, we have our previous region on same side. */
      break;
    }
  }

  /* Guard against flags slipping through that would have to be masked out in usages below. */
  BLI_assert(align1 == RGN_ALIGN_ENUM_FROM_MASK(align1));

  /* translate or close */
  if (region_iter) {
    if (align1 == RGN_ALIGN_LEFT) {
      if (region->winrct.xmax + region_iter->winx > area->winx - U.widget_unit) {
        region->flag |= RGN_FLAG_TOO_SMALL;
        return;
      }
      BLI_rcti_translate(&region->winrct, region_iter->winx, 0);
    }
    else if (align1 == RGN_ALIGN_RIGHT) {
      if (region->winrct.xmin - region_iter->winx < U.widget_unit) {
        region->flag |= RGN_FLAG_TOO_SMALL;
        return;
      }
      BLI_rcti_translate(&region->winrct, -region_iter->winx, 0);
    }
  }

  /* At this point, 'region' is in its final position and still open.
   * Make a final check it does not overlap any previous 'other side' region. */
  for (region_iter = region->prev; region_iter; region_iter = region_iter->prev) {
    if (region_is_hidden(region_iter)) {
      continue;
    }
    if (region_iter->flag & RGN_FLAG_POLL_FAILED) {
      continue;
    }
    if (!region_iter->overlap || (region_iter->alignment & RGN_SPLIT_PREV)) {
      continue;
    }

    const int align_iter = RGN_ALIGN_ENUM_FROM_MASK(region_iter->alignment);
    if (ELEM(align_iter, RGN_ALIGN_FLOAT)) {
      continue;
    }

    if ((align_iter != align) && BLI_rcti_isect(&region_iter->winrct, &region->winrct, nullptr)) {
      /* Left overlapping right or vice-versa, forbid this! */
      region->flag |= RGN_FLAG_TOO_SMALL;
      return;
    }
  }
}

bool ED_region_is_overlap(const int spacetype, const int regiontype)
{
  if (regiontype == RGN_TYPE_HUD) {
    return true;
  }
  if ((U.uiflag2 & USER_REGION_OVERLAP) == 0) {
    return false;
  }

  switch (spacetype) {
    case SPACE_NODE:
      return ELEM(regiontype,
                  RGN_TYPE_TOOLS,
                  RGN_TYPE_UI,
                  RGN_TYPE_ASSET_SHELF,
                  RGN_TYPE_ASSET_SHELF_HEADER);

    case SPACE_VIEW3D:
      if (regiontype == RGN_TYPE_HEADER) {
        /* Only treat as overlapped if there is transparency. */
        const bTheme *theme = ui::theme::theme_get();
        return theme->space_view3d.header[3] != 255;
      }
      return ELEM(regiontype,
                  RGN_TYPE_TOOLS,
                  RGN_TYPE_UI,
                  RGN_TYPE_TOOL_PROPS,
                  RGN_TYPE_FOOTER,
                  RGN_TYPE_TOOL_HEADER,
                  RGN_TYPE_ASSET_SHELF,
                  RGN_TYPE_ASSET_SHELF_HEADER);

    case SPACE_IMAGE:
      return ELEM(regiontype,
                  RGN_TYPE_TOOLS,
                  RGN_TYPE_UI,
                  RGN_TYPE_TOOL_PROPS,
                  RGN_TYPE_FOOTER,
                  RGN_TYPE_TOOL_HEADER,
                  RGN_TYPE_ASSET_SHELF,
                  RGN_TYPE_ASSET_SHELF_HEADER);

    default:
      /* Most editors do not support any region overlap. It is fine if newly-added space types also
       * default to not having region overlap; this 'switch' doesn't have to be religiously updated
       * for every newly added type. */
      return false;
  }
}

static void region_rect_recursive(
    ScrArea *area, ARegion *region, rcti *remainder, rcti *overlap_remainder, int quad)
{
  using namespace blender::ed;
  rcti *remainder_prev = remainder;

  if (region == nullptr) {
    return;
  }

  int prev_winx = region->winx;
  int prev_winy = region->winy;

  /* no returns in function, winrct gets set in the end again */
  BLI_rcti_init(&region->winrct, 0, 0, 0, 0);

  /* for test; allow split of previously defined region */
  if (region->alignment & RGN_SPLIT_PREV) {
    if (region->prev) {
      remainder = &region->prev->winrct;
    }
  }

  int alignment = RGN_ALIGN_ENUM_FROM_MASK(region->alignment);
  const bool is_unity_game_view = ED_area_is_unity_game_view(area);
  if (is_unity_game_view) {
    if (region->regiontype == RGN_TYPE_HEADER) {
      alignment = RGN_ALIGN_TOP;
      region->alignment = RGN_ALIGN_TOP;
    }
    else if (region->regiontype != RGN_TYPE_WINDOW) {
      region->flag |= RGN_FLAG_HIDDEN;
    }
  }
  const bool is_hidden = region_is_hidden(region);

  /* set here, assuming userpref switching forces to call this again */
  region->overlap = is_unity_game_view ? false :
                                         ED_region_is_overlap(area->spacetype, region->regiontype);

  /* clear state flags first */
  region->flag &= ~(RGN_FLAG_TOO_SMALL | RGN_FLAG_SIZE_CLAMP_X | RGN_FLAG_SIZE_CLAMP_Y);
  /* user errors */
  if ((region->next == nullptr) && !ELEM(alignment, RGN_ALIGN_QSPLIT, RGN_ALIGN_FLOAT)) {
    alignment = RGN_ALIGN_NONE;
  }

  /* If both the #ARegion.sizex/y and the #ARegionType.prefsizex/y are 0, the region is tagged as
   * too small, even before the layout for dynamically sized regions is created.
   * #wm_draw_window_offscreen() allows the layout to be created despite the #RGN_FLAG_TOO_SMALL
   * flag being set. But there may still be regions that don't have a separate #ARegionType.layout
   * callback. For those, set a default #ARegionType.prefsizex/y so they can become visible. */
  if ((region->flag & RGN_FLAG_DYNAMIC_SIZE) && !(region->runtime->type->layout)) {
    if ((region->sizex == 0) && (region->runtime->type->prefsizex == 0)) {
      region->runtime->type->prefsizex = AREAMINX;
    }
    if ((region->sizey == 0) && (region->runtime->type->prefsizey == 0)) {
      region->runtime->type->prefsizey = HEADERY;
    }
  }

  /* `prefsizex/y`, taking into account DPI. */
  int prefsizex = UI_SCALE_FAC *
                  ((region->sizex > 1) ? region->sizex + 0.5f : region->runtime->type->prefsizex);
  int prefsizey;

  if (region->regiontype == RGN_TYPE_HEADER) {
    prefsizey = ED_area_headersize();
  }
  else if (region->regiontype == RGN_TYPE_TOOL_HEADER) {
    prefsizey = ED_area_headersize();
  }
  else if (region->regiontype == RGN_TYPE_FOOTER) {
    prefsizey = ED_area_footersize();
  }
  else if (region->regiontype == RGN_TYPE_SCRUBBING) {
    prefsizey = 0.9f * ED_area_footersize();
  }
  else if (region->regiontype == RGN_TYPE_ASSET_SHELF) {
    prefsizey = region->sizey > 1 ? (UI_SCALE_FAC * (region->sizey + 0.5f)) :
                                    asset::shelf::region_prefsizey();
  }
  else if (region->regiontype == RGN_TYPE_ASSET_SHELF_HEADER) {
    prefsizey = asset::shelf::header_region_size();
  }
  else if (ED_area_is_global(area)) {
    prefsizey = ED_region_global_size_y();
  }
  else {
    prefsizey = UI_SCALE_FAC *
                (region->sizey > 1 ? region->sizey + 0.5f : region->runtime->type->prefsizey);
  }

  if (is_hidden || (region->flag & RGN_FLAG_POLL_FAILED)) {
    /* hidden is user flag */
  }
  else if (alignment == RGN_ALIGN_FLOAT) {
    /**
     * \note Currently this window type is only used for #RGN_TYPE_HUD,
     * We expect the panel to resize itself to be larger.
     *
     * This aligns to the lower left of the area.
     */
    const int size_min[2] = {UI_UNIT_X, UI_UNIT_Y};
    rcti overlap_remainder_margin = *overlap_remainder;

    BLI_rcti_resize(&overlap_remainder_margin,
                    max_ii(0, BLI_rcti_size_x(overlap_remainder) - UI_UNIT_X / 2),
                    max_ii(0, BLI_rcti_size_y(overlap_remainder) - UI_UNIT_Y / 2));
    region->winrct.xmin = overlap_remainder_margin.xmin + region->runtime->offset_x;
    region->winrct.ymin = overlap_remainder_margin.ymin + region->runtime->offset_y;
    if (region->runtime->flag & bke::ARegionRuntimeFlag::HUD_PADDING) {
      region->winrct.ymin += UI_UNIT_Y;
    }
    region->winrct.xmax = region->winrct.xmin + prefsizex - 1;
    region->winrct.ymax = region->winrct.ymin + prefsizey - 1;

    BLI_rcti_isect(&region->winrct, &overlap_remainder_margin, &region->winrct);

    if (BLI_rcti_size_x(&region->winrct) != prefsizex - 1) {
      region->flag |= RGN_FLAG_SIZE_CLAMP_X;
    }
    if (BLI_rcti_size_y(&region->winrct) != prefsizey - 1) {
      region->flag |= RGN_FLAG_SIZE_CLAMP_Y;
    }

    /* We need to use a test that won't have been previously clamped. */
    rcti winrct_test{};
    winrct_test.xmin = region->winrct.xmin;
    winrct_test.ymin = region->winrct.ymin;
    winrct_test.xmax = region->winrct.xmin + size_min[0];
    winrct_test.ymax = region->winrct.ymin + size_min[1];

    BLI_rcti_isect(&winrct_test, &overlap_remainder_margin, &winrct_test);
    if (BLI_rcti_size_x(&winrct_test) < size_min[0] || BLI_rcti_size_y(&winrct_test) < size_min[1])
    {
      region->flag |= RGN_FLAG_TOO_SMALL;
    }
  }
  else if (rct_fits(remainder, SCREEN_AXIS_V, 1) < 0 || rct_fits(remainder, SCREEN_AXIS_H, 1) < 0)
  {
    /* remainder is too small for any usage */
    region->flag |= RGN_FLAG_TOO_SMALL;
  }
  else if (alignment == RGN_ALIGN_NONE) {
    /* typically last region */
    region->winrct = *remainder;
    BLI_rcti_init(remainder, 0, 0, 0, 0);
  }
  else if (ELEM(alignment, RGN_ALIGN_TOP, RGN_ALIGN_BOTTOM)) {
    rcti *winrct = (region->overlap) ? overlap_remainder : remainder;

    if ((prefsizey == 0) || (rct_fits(winrct, SCREEN_AXIS_V, prefsizey) < (U.pixelsize * -2))) {
      region->flag |= RGN_FLAG_TOO_SMALL;
    }
    else {
      int fac = rct_fits(winrct, SCREEN_AXIS_V, prefsizey);

      if (fac < 0) {
        prefsizey += fac;
      }

      region->winrct = *winrct;

      if (alignment == RGN_ALIGN_TOP) {
        region->winrct.ymin = region->winrct.ymax - prefsizey + 1;
        winrct->ymax = region->winrct.ymin - 1;
      }
      else {
        region->winrct.ymax = region->winrct.ymin + prefsizey - 1;
        winrct->ymin = region->winrct.ymax + 1;
      }
      BLI_rcti_sanitize(winrct);
    }
  }
  else if (ELEM(alignment, RGN_ALIGN_LEFT, RGN_ALIGN_RIGHT)) {
    rcti *winrct = (region->overlap) ? overlap_remainder : remainder;
    const int width = BLI_rcti_size_x(winrct) + 1;
    if (prefsizex == 0) {
      region->flag |= RGN_FLAG_TOO_SMALL;
    }
    else if (width < prefsizex) {
      const float aspect = (region->v2d.flag & V2D_IS_INIT) ?
                               (BLI_rctf_size_y(&region->v2d.cur) /
                                (BLI_rcti_size_y(&region->v2d.mask) + 1)) :
                               1.0f;

      const bool has_tabs = BKE_regiontype_uses_category_tabs(region->runtime->type);
      const int min = int(UI_SCALE_FAC *
                          (has_tabs ? UI_PANEL_CATEGORY_MIN_SNAP_WIDTH : UI_TOOLBAR_WIDTH) /
                          aspect);
      if (width > min) {
        /* Adjust width to fit. */
        region->winrct = *winrct;
        BLI_rcti_sanitize(winrct);
      }
      else if (has_tabs) {
        /* Too narrow for content so show only the category tabs. */
        const int cat_min = int(UI_PANEL_CATEGORY_MIN_WIDTH * UI_SCALE_FAC / aspect);
        region->winrct = *winrct;
        if (alignment == RGN_ALIGN_RIGHT) {
          region->winrct.xmin = region->winrct.xmax - cat_min + 1;
        }
        else {
          region->winrct.xmax = region->winrct.xmin + cat_min - 1;
        }
        BLI_rcti_sanitize(winrct);
      }
      else {
        region->flag |= RGN_FLAG_TOO_SMALL;
      }
    }
    else {
      if (BKE_regiontype_uses_category_tabs(region->runtime->type)) {
        /* Update category tab width when #USER_UIFLAG2_PANEL_TABS_COMPACT flag is set/unset. */
        const float aspect = (region->v2d.flag & V2D_IS_INIT) ?
                                 (BLI_rctf_size_y(&region->v2d.cur) /
                                  (BLI_rcti_size_y(&region->v2d.mask) + 1)) :
                                 1.0f;
        const int tab_auto_snap_width = (UI_PANEL_CATEGORY_MIN_WIDTH + ui::PANEL_MIN_DRAW_WIDTH) *
                                        UI_SCALE_FAC / aspect;
        if (prefsizex < tab_auto_snap_width) {
          prefsizex = UI_PANEL_CATEGORY_MIN_WIDTH * UI_SCALE_FAC / aspect;
        }
      }
      int fac = rct_fits(winrct, SCREEN_AXIS_H, prefsizex);

      if (fac < 0) {
        prefsizex += fac;
      }

      region->winrct = *winrct;

      if (alignment == RGN_ALIGN_RIGHT) {
        region->winrct.xmin = region->winrct.xmax - prefsizex + 1;
        winrct->xmax = region->winrct.xmin - 1;
      }
      else {
        region->winrct.xmax = region->winrct.xmin + prefsizex - 1;
        winrct->xmin = region->winrct.xmax + 1;
      }
      BLI_rcti_sanitize(winrct);
    }
  }
  else if (ELEM(alignment, RGN_ALIGN_VSPLIT, RGN_ALIGN_HSPLIT)) {
    /* Percentage subdiv. */
    region->winrct = *remainder;

    if (alignment == RGN_ALIGN_HSPLIT) {
      if (rct_fits(remainder, SCREEN_AXIS_H, prefsizex) > 4) {
        region->winrct.xmax = BLI_rcti_cent_x(remainder);
        remainder->xmin = region->winrct.xmax + 1;
      }
      else {
        BLI_rcti_init(remainder, 0, 0, 0, 0);
      }
    }
    else {
      if (rct_fits(remainder, SCREEN_AXIS_V, prefsizey) > 4) {
        region->winrct.ymax = BLI_rcti_cent_y(remainder);
        remainder->ymin = region->winrct.ymax + 1;
      }
      else {
        BLI_rcti_init(remainder, 0, 0, 0, 0);
      }
    }
  }
  else if (alignment == RGN_ALIGN_QSPLIT) {
    region->winrct = *remainder;

    /* test if there's still 4 regions left */
    if (quad == 0) {
      ARegion *region_test = region->next;
      int count = 1;

      while (region_test) {
        region_test->alignment = RGN_ALIGN_QSPLIT;
        region_test = region_test->next;
        count++;
      }

      if (count != 4) {
        /* let's stop adding regions */
        BLI_rcti_init(remainder, 0, 0, 0, 0);
        if (G.debug & G_DEBUG) {
          printf("region quadsplit failed\n");
        }
      }
      else {
        quad = 1;
      }
    }
    if (quad) {
      const float ratio_x = (area->quadview_ratio[0] != 0.0f) ? area->quadview_ratio[0] : 0.5f;
      const float ratio_y = (area->quadview_ratio[1] != 0.0f) ? area->quadview_ratio[1] : 0.5f;
      const int x = remainder->xmin + int(float(remainder->xmax - remainder->xmin) * ratio_x);
      const int y = remainder->ymin + int(float(remainder->ymax - remainder->ymin) * ratio_y);

      region->runtime->quadview_index = bke::ARegionQuadviewIndex(quad);

      switch (region->runtime->quadview_index) {
        case bke::ARegionQuadviewIndex::BottomLeft:
          region->winrct.xmax = x;
          region->winrct.ymax = y;
          break;
        case bke::ARegionQuadviewIndex::TopLeft:
          region->winrct.xmax = x;
          region->winrct.ymin = y + 1;
          break;
        case bke::ARegionQuadviewIndex::BottomRight:
          region->winrct.xmin = x + 1;
          region->winrct.ymax = y;
          break;
        case bke::ARegionQuadviewIndex::TopRight:
          region->winrct.xmin = x + 1;
          region->winrct.ymin = y + 1;
          BLI_rcti_init(remainder, 0, 0, 0, 0);
          break;
        default:
          BLI_assert_unreachable();
      }

      /* Fix any negative dimensions. This can happen when a quad split 3d view gets too small.
       * (see #72200). */
      BLI_rcti_sanitize(&region->winrct);

      quad++;
    }
  }

  /* for speedup */
  region->winx = BLI_rcti_size_x(&region->winrct) + 1;
  region->winy = BLI_rcti_size_y(&region->winrct) + 1;

  if (region->winy <= U.border_width && !is_hidden) {
    /* Don't draw when just a couple pixels tall. #143617. */
    region->flag |= RGN_FLAG_TOO_SMALL;
  }

  /* If region opened normally, we store this for hide/reveal usage. */
  /* Prevent rounding errors for UI_SCALE_FAC multiply and divide. */
  if (region->winx > 1) {
    region->sizex = (region->winx + 0.5f) / UI_SCALE_FAC;
  }
  if (region->winy > 1) {
    region->sizey = (region->winy + 0.5f) / UI_SCALE_FAC;
  }

  /* exception for multiple overlapping regions on same spot */
  if (region->overlap && (alignment != RGN_ALIGN_FLOAT)) {
    region_overlap_fix(area, region);
  }

  /* Set `region->winrct` for action-zones. */
  if (is_hidden || (region->flag & RGN_FLAG_TOO_SMALL)) {
    region->winrct = (region->overlap) ? *overlap_remainder : *remainder;

    switch (alignment) {
      case RGN_ALIGN_TOP:
        region->winrct.ymin = region->winrct.ymax;
        break;
      case RGN_ALIGN_BOTTOM:
        region->winrct.ymax = region->winrct.ymin;
        break;
      case RGN_ALIGN_RIGHT:
        region->winrct.xmin = region->winrct.xmax;
        break;
      case RGN_ALIGN_LEFT:
        region->winrct.xmax = region->winrct.xmin;
        break;
      default:
        /* prevent winrct to be valid */
        region->winrct.xmax = region->winrct.xmin;
        break;
    }

    /* Size on one axis is now 0, the other axis may still be invalid (negative) though. */
    BLI_rcti_sanitize(&region->winrct);
  }

  /* restore prev-split exception */
  if (region->alignment & RGN_SPLIT_PREV) {
    if (region->prev) {
      remainder = remainder_prev;
      region->prev->winx = BLI_rcti_size_x(&region->prev->winrct) + 1;
      region->prev->winy = BLI_rcti_size_y(&region->prev->winrct) + 1;
    }
  }

  /* After non-overlapping region, all following overlapping regions
   * fit within the remaining space again. */
  if (!region->overlap) {
    *overlap_remainder = *remainder;
  }

  BLI_assert(BLI_rcti_is_valid(&region->winrct));

  region_rect_recursive(area, region->next, remainder, overlap_remainder, quad);

  /* Tag for redraw if size changes. */
  if (region->winx != prev_winx || region->winy != prev_winy) {
    /* 3D View needs a full rebuild in case a progressive render runs. Rest can live with
     * no-rebuild (e.g. Outliner) */
    if (area->spacetype == SPACE_VIEW3D) {
      ED_region_tag_redraw(region);
    }
    else {
      ED_region_tag_redraw_no_rebuild(region);
    }
  }

  /* Clear, initialize on demand. */
  region->runtime->visible_rect = rcti{};
}

static void area_calc_totrct(const bScreen *screen, ScrArea *area, const rcti *window_rect)
{
  /* Padding around each area, except at window edges. */
  const short px = short(std::max(float(U.border_width) * UI_SCALE_FAC, UI_SCALE_FAC));

  /* Padding at window edges. Cannot be less than border width. */
  const short px_edge = short(std::min(UI_SCALE_FAC * 2.0f, float(U.border_width) * UI_SCALE_FAC));

  area->totrct.xmin = area->v1->vec.x;
  area->totrct.xmax = area->v4->vec.x;
  area->totrct.ymin = area->v1->vec.y;
  area->totrct.ymax = area->v2->vec.y;

  /* Scale down totrct by the border size on all sides not at window edges. */
  if (!ED_area_is_global(area) && screen->state != SCREENFULL && !(screen->temp) &&
      !screen->areabase.is_single())
  {
    area->totrct.xmin += (area->totrct.xmin > window_rect->xmin) ? px : px_edge;
    area->totrct.xmax -= (area->totrct.xmax < (window_rect->xmax - 1)) ? px : px_edge;
    area->totrct.ymin += (area->totrct.ymin > window_rect->ymin) ? px : px_edge;

    if (area->totrct.ymax < (window_rect->ymax - 1)) {
      area->totrct.ymax -= px;
    }
    else if (!screen->areabase.is_single() || screen->state == SCREENMAXIMIZED) {
      /* Small gap below Top Bar. */
      area->totrct.ymax -= U.pixelsize;
    }
    else {
      area->totrct.ymax -= px_edge;
    }
  }
  /* Although the following asserts are correct they lead to a very unstable Blender.
   * And the asserts would fail even in 2.7x
   * (they were added in 2.8x as part of the top-bar commit).
   * For more details see #54864. */
#if 0
  BLI_assert(area->totrct.xmin >= 0);
  BLI_assert(area->totrct.xmax >= 0);
  BLI_assert(area->totrct.ymin >= 0);
  BLI_assert(area->totrct.ymax >= 0);
#endif

  /* for speedup */
  area->winx = BLI_rcti_size_x(&area->totrct) + 1;
  area->winy = BLI_rcti_size_y(&area->totrct) + 1;
}

/**
 * Update the `ARegion::visible` flag.
 */
static void region_evaluate_visibility(ARegion *region)
{
  bool hidden = (region->flag & (RGN_FLAG_POLL_FAILED | RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL)) !=
                0;

  if ((region->alignment & (RGN_SPLIT_PREV | RGN_ALIGN_HIDE_WITH_PREV)) && region->prev) {
    hidden = hidden || (region->prev->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_TOO_SMALL));
  }

  region->runtime->visible = !hidden;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Area & Region Initialization
 * \{ */

/**
 * \param region: Region, may be nullptr when adding handlers for \a area.
 */
static void ed_default_handlers(wmWindowManager *wm,
                                ScrArea *area,
                                ARegion *region,
                                ListBaseT<wmEventHandler> *handlers,
                                int flag)
{
  BLI_assert(region ? (&region->runtime->handlers == handlers) : (&area->handlers == handlers));

  if (ED_area_is_unity_game_view(area) && region != nullptr) {
    if (region->regiontype == RGN_TYPE_WINDOW) {
      flag &= ~(ED_KEYMAP_GIZMO | ED_KEYMAP_TOOL | ED_KEYMAP_GPENCIL);
    }
    else if (region->regiontype == RGN_TYPE_HEADER) {
      flag &= ~ED_KEYMAP_HEADER;
    }
  }

  /* NOTE: add-handler checks if it already exists. */

  /* XXX: it would be good to have bound-box checks for some of these. */
  if (flag & ED_KEYMAP_UI) {
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "User Interface", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);

    ListBaseT<wmDropBox> *dropboxes = WM_dropboxmap_find(
        "User Interface", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_dropbox_handler(handlers, dropboxes);

    /* user interface widgets */
    ui::region_handlers_add(handlers);
  }
  if (flag & ED_KEYMAP_GIZMO) {
    BLI_assert(region && ELEM(region->runtime->type->regionid, RGN_TYPE_WINDOW, RGN_TYPE_PREVIEW));
    if (region) {
      /* Anything else is confusing, only allow this. */
      BLI_assert(&region->runtime->handlers == handlers);
      if (region->runtime->gizmo_map == nullptr) {
        wmGizmoMapType_Params params{};
        params.spaceid = area->spacetype;
        params.regionid = region->runtime->type->regionid;
        region->runtime->gizmo_map = WM_gizmomap_new_from_type(&params);
      }
      WM_gizmomap_add_handlers(region, region->runtime->gizmo_map);
    }
  }
  if (flag & ED_KEYMAP_VIEW2D) {
    /* 2d-viewport handling+manipulation */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "View2D", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);
  }
  if (flag & ED_KEYMAP_ANIMATION) {
    wmKeyMap *keymap;

    /* time-markers */
    keymap = WM_keymap_ensure(wm->runtime->defaultconf, "Markers", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler_poll(handlers, keymap, WM_event_handler_region_marker_poll);

    /* time-scrub */
    keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Time Scrub", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler_poll(handlers, keymap, ED_time_scrub_event_in_region_poll);

    /* frame changing and timeline operators (for time spaces) */
    keymap = WM_keymap_ensure(wm->runtime->defaultconf, "Animation", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);
  }
  if (flag & ED_KEYMAP_TOOL) {
    if (flag & ED_KEYMAP_GIZMO) {
      WM_event_add_keymap_handler_dynamic(
          &region->runtime->handlers, WM_event_get_keymap_from_toolsystem_with_gizmos, area);
    }
    else {
      WM_event_add_keymap_handler_dynamic(
          &region->runtime->handlers, WM_event_get_keymap_from_toolsystem, area);
    }
  }
  if (flag & ED_KEYMAP_FRAMES) {
    /* frame changing/jumping (for all spaces) */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Frames", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);
  }
  if (flag & ED_KEYMAP_HEADER) {
    /* standard keymap for headers regions */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Region Context Menu", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);
  }
  if (flag & ED_KEYMAP_FOOTER) {
    /* standard keymap for footer regions */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Region Context Menu", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(handlers, keymap);
  }
  if (flag & ED_KEYMAP_NAVBAR) {
    /* standard keymap for Navigation bar regions */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Region Context Menu", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(&region->runtime->handlers, keymap);
  }
  if (flag & ED_KEYMAP_ASSET_SHELF) {
    /* standard keymap for asset shelf regions */
    wmKeyMap *keymap = WM_keymap_ensure(
        wm->runtime->defaultconf, "Asset Shelf", SPACE_EMPTY, RGN_TYPE_WINDOW);
    WM_event_add_keymap_handler(&region->runtime->handlers, keymap);
  }

  /* Keep last because of LMB/RMB handling, see: #57527. */
  if (flag & ED_KEYMAP_GPENCIL) {
    /* grease pencil */
    {
      wmKeyMap *keymap = WM_keymap_ensure(
          wm->runtime->defaultconf, "Grease Pencil", SPACE_EMPTY, RGN_TYPE_WINDOW);
      WM_event_add_keymap_handler(handlers, keymap);
    }
  }
}

void ED_area_update_region_sizes(wmWindowManager *wm, wmWindow *win, ScrArea *area)
{
  if (!(area->flag & AREA_FLAG_REGION_SIZE_UPDATE)) {
    return;
  }
  const bScreen *screen = WM_window_get_active_screen(win);

  rcti window_rect;
  WM_window_screen_rect_calc(win, &window_rect);
  area_calc_totrct(screen, area, &window_rect);

  /* region rect sizes */
  rcti rect = area->totrct;
  if (ED_area_has_unity_tabbar(screen, area)) {
    rect.ymax = std::max(rect.ymin, rect.ymax - ED_area_unity_tabbar_size());
  }
  rcti overlap_rect = rect;
  region_rect_recursive(area, area->regionbase.first(), &rect, &overlap_rect, 0);

  /* Dynamically sized regions may have changed region sizes, so we have to force azone update. */
  area_azone_init(win, screen, area);

  for (ARegion &region : area->regionbase) {
    if (region.flag & RGN_FLAG_POLL_FAILED) {
      continue;
    }
    region_evaluate_visibility(&region);

    /* region size may have changed, init does necessary adjustments */
    if (region.runtime->type->init) {
      region.runtime->type->init(wm, &region);
    }

    /* Some AZones use View2D data which is only updated in region init, so call that first! */
    region_azones_add(screen, area, &region);
  }
  ED_area_azones_update(area, win->runtime->eventstate->xy);

  area->flag &= ~AREA_FLAG_REGION_SIZE_UPDATE;
}

bool ED_area_has_shared_border(ScrArea *a, ScrArea *b)
{
  return area_getorientation(a, b) != -1;
}

/**
 * Setup a known space type in the event a file with an unknown space-type is loaded.
 */
static void area_init_type_fallback(ScrArea *area, eSpace_Type space_type)
{
  BLI_assert(area->type == nullptr);
  area->spacetype = space_type;
  area->type = BKE_spacetype_from_id(area->spacetype);

  SpaceLink *sl = nullptr;
  for (SpaceLink &sl_iter : area->spacedata) {
    if (sl_iter.spacetype == space_type) {
      sl = &sl_iter;
      break;
    }
  }
  if (sl) {
    SpaceLink *sl_old = area->spacedata.first();
    if (sl != sl_old) [[likely]] {
      BLI_remlink(&area->spacedata, sl);
      BLI_addhead(&area->spacedata, sl);

      /* swap regions */
      sl_old->regionbase = area->regionbase;
      area->regionbase = sl->regionbase;
      sl->regionbase.clear_no_delete();
    }
  }
  else {
    screen_area_spacelink_add(nullptr, area, space_type);
  }
}

void ED_area_and_region_types_init(ScrArea *area)
{
  area->type = BKE_spacetype_from_id(area->spacetype);

  if (area->type == nullptr) {
    area_init_type_fallback(area, SPACE_VIEW3D);
    BLI_assert(area->type != nullptr);
  }

  for (ARegion &region : area->regionbase) {
    region.runtime->type = BKE_regiontype_from_id(area->type, region.regiontype);
    /* Invalid region types may be stored in files (e.g. for new files), but they should be handled
     * on file read already, see #BKE_screen_area_blend_read_lib(). */
    BLI_assert_msg(region.runtime->type != nullptr, "Region type not valid for this space type");
  }
}

void ED_area_init(bContext *C, const wmWindow *win, ScrArea *area)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  WorkSpace *workspace = WM_window_get_active_workspace(win);
  const bScreen *screen = BKE_workspace_active_screen_get(win->workspace_hook);
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = WM_window_get_active_scene(win);
  ViewLayer *view_layer = WM_window_get_active_view_layer(win);

  if (ED_area_is_global(area) && (area->global->flag & GLOBAL_AREA_IS_HIDDEN)) {
    return;
  }

  rcti window_rect;
  WM_window_screen_rect_calc(win, &window_rect);

  ED_area_and_region_types_init(area);
  if (!ED_area_is_global(area)) {
    ED_area_unity_tabs_ensure(area);
  }

  /* area sizes */
  area_calc_totrct(screen, area, &window_rect);

  area_regions_poll(C, screen, area);

  /* region rect sizes */
  rcti rect = area->totrct;
  if (ED_area_has_unity_tabbar(screen, area)) {
    rect.ymax = std::max(rect.ymin, rect.ymax - ED_area_unity_tabbar_size());
  }
  rcti overlap_rect = rect;
  region_rect_recursive(area, area->regionbase.first(), &rect, &overlap_rect, 0);
  area->flag &= ~AREA_FLAG_REGION_SIZE_UPDATE;

  /* default area handlers */
  ed_default_handlers(wm, area, nullptr, &area->handlers, area->type->keymapflag);
  /* checks spacedata, adds own handlers */
  if (area->type->init) {
    area->type->init(wm, area);
  }

  /* clear all azones, add the area triangle widgets */
  area_azone_init(win, screen, area);

  /* region windows, default and own handlers */
  for (ARegion &region : area->regionbase) {
    region_evaluate_visibility(&region);

    if (region.runtime->visible) {
      /* default region handlers */
      ed_default_handlers(
          wm, area, &region, &region.runtime->handlers, region.runtime->type->keymapflag);
      /* own handlers */
      if (region.runtime->type->init) {
        region.runtime->type->init(wm, &region);
      }
    }
    else {
      /* prevent uiblocks to run */
      ui::blocklist_free(nullptr, &region);
    }

    /* Some AZones use View2D data which is only updated in region init, so call that first! */
    region_azones_add(screen, area, &region);
  }

  /* Avoid re-initializing tools while resizing areas & regions. */
  if ((G.moving & G_TRANSFORM_WM) == 0) {
    if ((1 << area->spacetype) & WM_TOOLSYSTEM_SPACE_MASK) {
      if (WM_toolsystem_refresh_screen_area(*bmain, workspace, scene, view_layer, area) ||
          /* When the tool is null it may not be initialized.
           * This happens when switching to a new area, see: #126990.
           *
           * NOTE(@ideasman42): There is a possible down-side here: when refreshing
           * tools results in a null value, refreshing won't be skipped here as intended.
           * As it happens, spaces that use tools will practically always have a default tool. */
          (area->runtime.tool == nullptr))
      {
        /* Only re-initialize as needed to prevent redundant updates as they
         * can cause gizmos to flicker when the flag is set continuously, see: #126525. */
        area->flag |= AREA_FLAG_ACTIVE_TOOL_UPDATE;
      }
    }
    else {
      area->runtime.tool = nullptr;
      area->runtime.is_tool_set = true;
    }
  }
}

static void area_offscreen_init(ScrArea *area)
{
  area->flag |= AREA_FLAG_OFFSCREEN;
  area->type = BKE_spacetype_from_id(area->spacetype);
  /* Off screen areas are only ever created at run-time,
   * so there is no reason for the type to be unknown. */
  BLI_assert(area->type != nullptr);

  for (ARegion &region : area->regionbase) {
    region.runtime->type = BKE_regiontype_from_id(area->type, region.regiontype);
  }
}

ScrArea *ED_area_offscreen_create(wmWindow *win, eSpace_Type space_type)
{
  ScrArea *area = MEM_new<ScrArea>(__func__);
  area->spacetype = space_type;

  screen_area_spacelink_add(WM_window_get_active_scene(win), area, space_type);
  area_offscreen_init(area);

  return area;
}

static void area_offscreen_exit(wmWindowManager *wm, wmWindow *win, ScrArea *area)
{
  if (area->type && area->type->exit) {
    area->type->exit(wm, area);
  }

  for (ARegion &region : area->regionbase) {
    if (region.runtime->type && region.runtime->type->exit) {
      region.runtime->type->exit(wm, &region);
    }

    WM_event_modal_handler_region_replace(win, &region, nullptr);
    WM_draw_region_free(&region);
    region.runtime->visible = false;

    MEM_SAFE_DELETE(region.runtime->headerstr);

    if (region.runtime->regiontimer) {
      WM_event_timer_remove(wm, win, region.runtime->regiontimer);
      region.runtime->regiontimer = nullptr;
    }

    if (wm->runtime->message_bus) {
      WM_msgbus_clear_by_owner(wm->runtime->message_bus, &region);
    }
  }

  WM_event_modal_handler_area_replace(win, area, nullptr);
}

void ED_area_offscreen_free(wmWindowManager *wm, wmWindow *win, ScrArea *area)
{
  area_offscreen_exit(wm, win, area);

  BKE_screen_area_free(area);
  MEM_delete(area);
}

static void region_update_rect(ARegion *region)
{
  region->winx = BLI_rcti_size_x(&region->winrct) + 1;
  region->winy = BLI_rcti_size_y(&region->winrct) + 1;

  /* v2d mask is used to subtract scrollbars from a 2d view. Needs initialize here. */
  BLI_rcti_init(&region->v2d.mask, 0, region->winx - 1, 0, region->winy - 1);
}

void ED_region_update_rect(ARegion *region)
{
  region_update_rect(region);
}

void ED_region_floating_init(ARegion *region)
{
  BLI_assert(region->alignment == RGN_ALIGN_FLOAT);

  /* refresh can be called before window opened */
  region_evaluate_visibility(region);

  region_update_rect(region);
}

void ED_region_cursor_set(wmWindow *win, ScrArea *area, ARegion *region)
{
  if (region && region->runtime->type && region->runtime->type->do_lock) {
    WM_cursor_set(win, WM_CURSOR_DEFAULT);
    return;
  }

  if (region != nullptr) {
    if ((region->runtime->gizmo_map != nullptr) &&
        WM_gizmomap_cursor_set(region->runtime->gizmo_map, win))
    {
      return;
    }
    if (area && region->runtime->type && region->runtime->type->cursor) {
      region->runtime->type->cursor(win, area, region);
      return;
    }
  }

  if (WM_cursor_set_from_tool(win, area, region)) {
    return;
  }

  WM_cursor_set(win, WM_CURSOR_DEFAULT);
}

void ED_region_visibility_change_update_ex(
    bContext *C, ScrArea *area, ARegion *region, bool is_hidden, bool do_init)
{
  if (is_hidden) {
    WM_event_remove_handlers(C, &region->runtime->handlers);
    /* Needed to close any open pop-overs which would otherwise remain open,
     * crashing on attempting to refresh. See: #93410.
     *
     * When #ED_area_init frees buttons via #blocklist_free a nullptr context
     * is passed, causing the free not to remove menus or their handlers. */
    ui::UI_region_free_active_but_all(C, region);
  }

  if (do_init) {
    ED_area_init(C, CTX_wm_window(C), area);
    ED_area_tag_redraw(area);
  }
}

void ED_region_visibility_change_update(bContext *C, ScrArea *area, ARegion *region)
{
  const bool is_hidden = region->flag & (RGN_FLAG_HIDDEN | RGN_FLAG_POLL_FAILED);
  const bool do_init = true;
  ED_region_visibility_change_update_ex(C, area, region, is_hidden, do_init);
}

void region_toggle_hidden(bContext *C, ARegion *region, const bool do_fade)
{
  ScrArea *area = CTX_wm_area(C);

  region->flag ^= RGN_FLAG_HIDDEN;

  if (do_fade && region->overlap && !(U.uiflag & USER_REDUCE_MOTION) &&
      !region->runtime->regiontimer)
  {
    /* starts a timer, and in end calls the stuff below itself (region_sblend_invoke()) */
    ED_region_visibility_change_update_animated(C, area, region);
  }
  else {
    ED_region_visibility_change_update(C, area, region);
  }
}

void ED_region_toggle_hidden(bContext *C, ARegion *region)
{
  region_toggle_hidden(C, region, true);
}

void ED_area_data_copy(ScrArea *area_dst, ScrArea *area_src, const bool do_free)
{
  if (do_free) {
    BKE_screen_area_free(area_dst);
  }

  BKE_area_copy(area_dst, area_src);
}

void ED_area_data_swap(ScrArea *area_dst, ScrArea *area_src)
{
  std::swap(area_dst->spacetype, area_src->spacetype);
  std::swap(area_dst->type, area_src->type);

  std::swap(area_dst->spacedata, area_src->spacedata);
  std::swap(area_dst->regionbase, area_src->regionbase);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Alignment Syncing for Space Switching
 * \{ */

/**
 * Store the alignment & other info per region type
 * (use as a region-type aligned array).
 *
 * \note Currently this is only done for headers,
 * we might want to do this with the tool-bar in the future too.
 */
struct RegionTypeAlignInfo {
  struct {
    /**
     * Values match #ARegion.alignment without flags (see #RGN_ALIGN_ENUM_FROM_MASK).
     * store all so we can sync alignment without adding extra checks.
     */
    short alignment;
    /**
     * Needed for detecting which header displays the space-type switcher.
     */
    bool hidden;
  } by_type[RGN_TYPE_NUM];
};

static void region_align_info_from_area(ScrArea *area, RegionTypeAlignInfo *r_align_info)
{
  for (int index = 0; index < RGN_TYPE_NUM; index++) {
    r_align_info->by_type[index].alignment = -1;
    /* Default to true, when it doesn't exist - it's effectively hidden. */
    r_align_info->by_type[index].hidden = true;
  }

  for (ARegion &region : area->regionbase) {
    if (region.flag & RGN_FLAG_POLL_FAILED) {
      continue;
    }

    const int index = region.regiontype;
    if (uint(index) < RGN_TYPE_NUM) {
      r_align_info->by_type[index].alignment = RGN_ALIGN_ENUM_FROM_MASK(region.alignment);
      r_align_info->by_type[index].hidden = (region.flag & RGN_FLAG_HIDDEN) != 0;
    }
  }
}

/**
 * Keeping alignment between headers keep the space-type selector button in the same place.
 * This is complicated by the editor-type selector being placed on the header
 * closest to the screen edge which changes based on hidden state.
 *
 * The tool-header is used when visible, otherwise the header is used.
 */
static short region_alignment_from_header_and_tool_header_state(
    const RegionTypeAlignInfo *region_align_info, const short fallback)
{
  const short header_alignment = region_align_info->by_type[RGN_TYPE_HEADER].alignment;
  const short tool_header_alignment = region_align_info->by_type[RGN_TYPE_TOOL_HEADER].alignment;

  const bool header_hidden = region_align_info->by_type[RGN_TYPE_HEADER].hidden;
  const bool tool_header_hidden = region_align_info->by_type[RGN_TYPE_TOOL_HEADER].hidden;

  if ((tool_header_alignment != -1) &&
      /* If tool-header is hidden, use header alignment. */
      ((tool_header_hidden == false) ||
       /* Don't prioritize the tool-header if both are hidden (behave as if both are visible).
        * Without this, switching to a space with headers hidden will flip the alignment
        * upon switching to a space with visible headers. */
       (header_hidden && tool_header_hidden)))
  {
    return tool_header_alignment;
  }
  if (header_alignment != -1) {
    return header_alignment;
  }
  return fallback;
}

/**
 * Notes on header alignment syncing.
 *
 * This is as involved as it is because:
 *
 * - There are currently 3 kinds of headers.
 * - All headers can independently visible & flipped to another side
 *   (except for the tool-header that depends on the header visibility).
 * - We don't want the space-switching button to flip when switching spaces.
 *   From the user perspective it feels like a bug to move the button you click on
 *   to the opposite side of the area.
 * - The space-switcher may be on either the header or the tool-header
 *   depending on the tool-header visibility.
 *
 * How this works:
 *
 * - When headers match on both spaces, we copy the alignment
 *   from the previous regions to the next regions when syncing.
 * - Otherwise detect the _primary_ header (the one that shows the space type)
 *   and use this to set alignment for the headers in the destination area.
 * - Header & tool-header/footer may be on opposite sides, this is preserved when syncing.
 */
static void region_align_info_to_area_for_headers(const RegionTypeAlignInfo *region_align_info_src,
                                                  const RegionTypeAlignInfo *region_align_info_dst,
                                                  ARegion *region_by_type[RGN_TYPE_NUM])
{
  /* Abbreviate access. */
  const short header_alignment_src = region_align_info_src->by_type[RGN_TYPE_HEADER].alignment;
  const short tool_header_alignment_src =
      region_align_info_src->by_type[RGN_TYPE_TOOL_HEADER].alignment;

  const bool tool_header_hidden_src = region_align_info_src->by_type[RGN_TYPE_TOOL_HEADER].hidden;

  const short primary_header_alignment_src = region_alignment_from_header_and_tool_header_state(
      region_align_info_src, -1);

  /* Neither alignments are usable, don't sync. */
  if (primary_header_alignment_src == -1) {
    return;
  }

  const short header_alignment_dst = region_align_info_dst->by_type[RGN_TYPE_HEADER].alignment;
  const short tool_header_alignment_dst =
      region_align_info_dst->by_type[RGN_TYPE_TOOL_HEADER].alignment;
  const short footer_alignment_dst = region_align_info_dst->by_type[RGN_TYPE_FOOTER].alignment;

  const bool tool_header_hidden_dst = region_align_info_dst->by_type[RGN_TYPE_TOOL_HEADER].hidden;

  /* New synchronized alignments to set (or ignore when left as -1). */
  short header_alignment_sync = -1;
  short tool_header_alignment_sync = -1;
  short footer_alignment_sync = -1;

  /* Both source/destination areas have same region configurations regarding headers.
   * Simply copy the values. */
  if (((header_alignment_src != -1) == (header_alignment_dst != -1)) &&
      ((tool_header_alignment_src != -1) == (tool_header_alignment_dst != -1)) &&
      (tool_header_hidden_src == tool_header_hidden_dst))
  {
    if (header_alignment_dst != -1) {
      header_alignment_sync = header_alignment_src;
    }
    if (tool_header_alignment_dst != -1) {
      tool_header_alignment_sync = tool_header_alignment_src;
    }
  }
  else {
    /* Not an exact match, check the space selector isn't moving. */
    const short primary_header_alignment_dst = region_alignment_from_header_and_tool_header_state(
        region_align_info_dst, -1);

    if (primary_header_alignment_src != primary_header_alignment_dst) {
      if ((header_alignment_dst != -1) && (tool_header_alignment_dst != -1)) {
        if (header_alignment_dst == tool_header_alignment_dst) {
          /* Apply to both. */
          tool_header_alignment_sync = primary_header_alignment_src;
          header_alignment_sync = primary_header_alignment_src;
        }
        else {
          /* Keep on opposite sides. */
          tool_header_alignment_sync = primary_header_alignment_src;
          header_alignment_sync = (tool_header_alignment_sync == RGN_ALIGN_BOTTOM) ?
                                      RGN_ALIGN_TOP :
                                      RGN_ALIGN_BOTTOM;
        }
      }
      else {
        /* Apply what we can to regions that exist. */
        if (header_alignment_dst != -1) {
          header_alignment_sync = primary_header_alignment_src;
        }
        if (tool_header_alignment_dst != -1) {
          tool_header_alignment_sync = primary_header_alignment_src;
        }
      }
    }
  }

  if (footer_alignment_dst != -1) {
    if ((header_alignment_dst != -1) && (header_alignment_dst == footer_alignment_dst)) {
      /* Apply to both. */
      footer_alignment_sync = primary_header_alignment_src;
    }
    else {
      /* Keep on opposite sides. */
      footer_alignment_sync = (primary_header_alignment_src == RGN_ALIGN_BOTTOM) ?
                                  RGN_ALIGN_TOP :
                                  RGN_ALIGN_BOTTOM;
    }
  }

  /* Finally apply synchronized flags. */
  if (header_alignment_sync != -1) {
    ARegion *region = region_by_type[RGN_TYPE_HEADER];
    if (region != nullptr) {
      region->alignment = RGN_ALIGN_ENUM_FROM_MASK(eRegion_Alignment(header_alignment_sync)) |
                          RGN_ALIGN_FLAG_FROM_MASK(region->alignment);
    }
  }

  if (tool_header_alignment_sync != -1) {
    ARegion *region = region_by_type[RGN_TYPE_TOOL_HEADER];
    if (region != nullptr) {
      region->alignment = RGN_ALIGN_ENUM_FROM_MASK(eRegion_Alignment(tool_header_alignment_sync)) |
                          RGN_ALIGN_FLAG_FROM_MASK(region->alignment);
    }
  }

  if (footer_alignment_sync != -1) {
    ARegion *region = region_by_type[RGN_TYPE_FOOTER];
    if (region != nullptr) {
      region->alignment = RGN_ALIGN_ENUM_FROM_MASK(eRegion_Alignment(footer_alignment_sync)) |
                          RGN_ALIGN_FLAG_FROM_MASK(region->alignment);
    }
  }
}

static void region_align_info_to_area(
    ScrArea *area, const RegionTypeAlignInfo region_align_info_src[RGN_TYPE_NUM])
{
  ARegion *region_by_type[RGN_TYPE_NUM] = {nullptr};
  for (ARegion &region : area->regionbase) {
    const int index = region.regiontype;
    if (uint(index) < RGN_TYPE_NUM) {
      region_by_type[index] = &region;
    }
  }

  RegionTypeAlignInfo region_align_info_dst;
  region_align_info_from_area(area, &region_align_info_dst);

  if ((region_by_type[RGN_TYPE_HEADER] != nullptr) ||
      (region_by_type[RGN_TYPE_TOOL_HEADER] != nullptr))
  {
    region_align_info_to_area_for_headers(
        region_align_info_src, &region_align_info_dst, region_by_type);
  }

  /* Note that we could support other region types. */
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Space Switching
 * \{ */

void ED_area_swapspace(bContext *C, ScrArea *sa1, ScrArea *sa2)
{
  ScrArea *tmp = MEM_new<ScrArea>(__func__);
  wmWindow *win = CTX_wm_window(C);

  ED_area_exit(C, sa1);
  ED_area_exit(C, sa2);

  ED_area_data_copy(tmp, sa1, false);
  ED_area_data_copy(sa1, sa2, true);
  ED_area_data_copy(sa2, tmp, true);
  ED_area_init(C, win, sa1);
  ED_area_init(C, win, sa2);

  BKE_screen_area_free(tmp);
  MEM_delete(tmp);

  /* The areas being swapped could be between different windows,
   * so clear screen active region pointers. This is set later
   * through regular operations. #141313. */
  wmWindowManager *wm = CTX_wm_manager(C);
  for (wmWindow &win : wm->windows) {
    if (bScreen *screen = WM_window_get_active_screen(&win)) {
      screen->active_region = nullptr;
    }
  }

  /* tell WM to refresh, cursor types etc */
  WM_event_add_mousemove(win);

  ED_area_tag_redraw(sa1);
  ED_area_tag_refresh(sa1);
  ED_area_tag_redraw(sa2);
  ED_area_tag_refresh(sa2);
}

void ED_area_newspace(bContext *C, ScrArea *area, int type, const bool skip_region_exit)
{
  wmWindow *win = CTX_wm_window(C);
  SpaceType *st = BKE_spacetype_from_id(type);

  if (area->spacetype != type) {
    SpaceLink *slold = area->spacedata.first_as<SpaceLink>();
    /* store area->type->exit callback */
    void (*area_exit)(wmWindowManager *, ScrArea *) = area->type ? area->type->exit : nullptr;
    /* When the user switches between space-types from the type-selector,
     * changing the header-type is jarring (especially when using Ctrl-MouseWheel).
     *
     * However, add-on install for example, forces the header to the top which shouldn't
     * be applied back to the previous space type when closing - see: #57724
     *
     * Newly-created windows won't have any space data, use the alignment
     * the space type defaults to in this case instead
     * (needed for preferences to have space-type on bottom).
     */

    bool sync_header_alignment = false;
    RegionTypeAlignInfo region_align_info[RGN_TYPE_NUM];
    if ((slold != nullptr) && (slold->link_flag & SPACE_FLAG_TYPE_TEMPORARY) == 0) {
      region_align_info_from_area(area, region_align_info);
      sync_header_alignment = true;
    }

    /* in some cases (opening temp space) we don't want to
     * call area exit callback, so we temporarily unset it */
    if (skip_region_exit && area->type) {
      area->type->exit = nullptr;
    }

    ED_area_exit(C, area);

#ifdef WITH_INPUT_IME
    /* Will be null for newly opened windows (file selector for e.g.). */
    if (win->runtime && win->runtime->ghostwin) {
      /* End any active IME session - the old space type's cursor_ime is no longer valid. */
      WM_window_IME_end(win);
    }
#endif

    /* restore old area exit callback */
    if (skip_region_exit && area->type) {
      area->type->exit = area_exit;
    }

    area->spacetype = type;
    area->type = st;

    /* If st->create may be called, don't use context until then. The
     * area->type->context() callback has changed but data may be invalid
     * (e.g. with properties editor) until space-data is properly created */

    /* check previously stored space */
    const bool unity_mode = (U.window_management_mode == USER_WM_UNITY);
    const bool was_open_tab = (slold != nullptr) &&
                              ((slold->link_flag & SPACE_FLAG_TAB_OPEN) != 0);
    const uint8_t prev_tab_order = slold ? ED_spacelink_unity_tab_order_get(slold) : 0;

    SpaceLink *sl = nullptr;
    for (SpaceLink &sl_iter : area->spacedata) {
      if (sl_iter.spacetype == type) {
        /* In Unity tabbed mode, never hijack another open sibling tab when changing editor type
         * in-place on the current tab. */
        if (unity_mode && (&sl_iter != slold) && (sl_iter.link_flag & SPACE_FLAG_TAB_OPEN) &&
            !(sl_iter.link_flag & SPACE_FLAG_TYPE_TEMPORARY))
        {
          continue;
        }
        sl = &sl_iter;
        break;
      }
    }

    /* old spacedata... happened during work on 2.50, remove */
    if (sl && sl->regionbase.is_empty()) {
      st->free(sl);
      BLI_freelinkN(&area->spacedata, sl);
      if (slold == sl) {
        slold = nullptr;
      }
      sl = nullptr;
    }

    if (sl) {
      /* swap regions */
      slold->regionbase = area->regionbase;
      area->regionbase = sl->regionbase;
      sl->regionbase.clear_no_delete();
      /* SPACE_FLAG_TYPE_WAS_ACTIVE is only used to go back to a previously active space that is
       * overlapped by temporary ones. It's now properly activated, so the flag should be cleared
       * at this point. */
      sl->link_flag &= ~SPACE_FLAG_TYPE_WAS_ACTIVE;

      /* put in front of list */
      BLI_remlink(&area->spacedata, sl);
      BLI_addhead(&area->spacedata, sl);
    }
    else {
      /* new space */
      if (st) {
        /* Don't get scene from context here which may depend on space-data. */
        Scene *scene = WM_window_get_active_scene(win);
        sl = st->create(area, scene);
        BLI_addhead(&area->spacedata, sl);

        /* swap regions */
        if (slold) {
          slold->regionbase = area->regionbase;
        }
        area->regionbase = sl->regionbase;
        sl->regionbase.clear_no_delete();
      }
    }

    if (sl && !skip_region_exit && was_open_tab) {
      if (slold && slold != sl && !(slold->link_flag & SPACE_FLAG_TYPE_TEMPORARY)) {
        slold->link_flag &= ~SPACE_FLAG_TAB_OPEN;
      }
      sl->link_flag |= SPACE_FLAG_TAB_OPEN;
      ED_spacelink_unity_tab_order_set(sl, prev_tab_order);
      ED_spacelink_unity_tab_preset_set(sl, UNITY_TAB_PRESET_DEFAULT);
    }

    /* Sync header alignment. */
    if (sync_header_alignment) {
      region_align_info_to_area(area, region_align_info);
    }

    ED_area_init(C, win, area);

    /* tell WM to refresh, cursor types etc */
    WM_event_add_mousemove(win);

    /* send space change notifier */
    WM_event_add_notifier(C, NC_SPACE | ND_SPACE_CHANGED, area);

    ED_area_tag_refresh(area);
  }

  /* Set area space subtype if applicable. */
  if (st && st->space_subtype_item_extend != nullptr) {
    if (area->butspacetype_subtype == -1) {
      /* Indication (probably from space_type_set_or_cycle) to ignore the
       * area's current subtype and use last-used, as saved in the space. */
      area->butspacetype_subtype = st->space_subtype_get(area);
    }
    st->space_subtype_set(area, area->butspacetype_subtype);

    /* The sub-type sets the mode which selects the tool. */
    if ((1 << area->spacetype) & WM_TOOLSYSTEM_SPACE_MASK_MODE_FROM_SPACE) {
      area->runtime.tool = nullptr;
      area->runtime.is_tool_set = false;
      area->flag |= AREA_FLAG_ACTIVE_TOOL_UPDATE;
    }
  }

  /* Whether setting a subtype or not we need to clear this value. Not just unneeded
   * but can interfere with the next change. Operations can change the type without
   * specifying a subtype (assumed zero) and we don't want to use the old subtype. */
  area->butspacetype_subtype = 0;

  if (BLI_listbase_is_single(&CTX_wm_screen(C)->areabase)) {
    /* If there is only one area update the window title. */
    WM_window_title_refresh(CTX_wm_manager(C), CTX_wm_window(C));
  }

  /* See #WM_capabilities_flag code-comments for details on the background check. */
  if (!G.background) {
    /* If window decoration styles are supported, send a notification to re-apply them. */
    if (WM_capabilities_flag() & WM_CAPABILITY_WINDOW_DECORATION_STYLES) {
      WM_event_add_notifier(C, NC_WINDOW, nullptr);
    }
  }

  /* also redraw when re-used */
  ED_area_tag_redraw(area);
}

static SpaceLink *area_get_prevspace(ScrArea *area)
{
  SpaceLink *sl = area->spacedata.first_as<SpaceLink>();

  /* First toggle to the next temporary space in the list. */
  for (SpaceLink *sl_iter = sl->next; sl_iter; sl_iter = sl_iter->next) {
    if (sl_iter->link_flag & SPACE_FLAG_TYPE_TEMPORARY) {
      return sl_iter;
    }
  }

  /* No temporary space, find the item marked as last active. */
  for (SpaceLink *sl_iter = sl->next; sl_iter; sl_iter = sl_iter->next) {
    if (sl_iter->link_flag & SPACE_FLAG_TYPE_WAS_ACTIVE) {
      return sl_iter;
    }
  }

  /* If neither is found, we can just return to the regular previous one. */
  return sl->next;
}

void ED_area_prevspace(bContext *C, ScrArea *area)
{
  SpaceLink *sl = area->spacedata.first_as<SpaceLink>();
  SpaceLink *prevspace = sl ? area_get_prevspace(area) : nullptr;

  if (prevspace) {
    if (U.window_management_mode == USER_WM_UNITY && (prevspace->link_flag & SPACE_FLAG_TAB_OPEN))
    {
      sl->link_flag &= ~(SPACE_FLAG_TYPE_TEMPORARY | SPACE_FLAG_TAB_OPEN);
      ED_area_unity_tab_activate(C, CTX_wm_window(C), area, prevspace);
    }
    else {
      /* Specify that we want last-used if there are subtypes. */
      area->butspacetype_subtype = -1;
      ED_area_newspace(C, area, prevspace->spacetype, false);
      /* We've exited the space, so it can't be considered temporary anymore. */
      sl->link_flag &= ~SPACE_FLAG_TYPE_TEMPORARY;
    }
  }
  else {
    /* no change */
    return;
  }
  /* If this is a stacked full-screen, changing to previous area exits it (meaning we're still in a
   * full-screen, but not in a stacked one). */
  area->flag &= ~AREA_FLAG_STACKED_FULLSCREEN;

  ED_area_tag_redraw(area);

  /* send space change notifier */
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_CHANGED, area);
}

int ED_area_header_switchbutton(const bContext *C, ui::Block *block, int yco)
{
  ScrArea *area = CTX_wm_area(C);
  bScreen *screen = CTX_wm_screen(C);
  int xco = 0.4 * U.widget_unit;

  PointerRNA areaptr = RNA_pointer_create_discrete(&(screen->id), RNA_Area, area);

  uiDefButR(block,
            ui::ButtonType::Menu,
            "",
            xco,
            yco,
            1.6 * U.widget_unit,
            U.widget_unit,
            &areaptr,
            "ui_type",
            0,
            0.0f,
            0.0f,
            "");

  return xco + 1.7 * U.widget_unit;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Clearing
 * \{ */

static ThemeColorID region_background_color_id(const bContext * /*C*/, const ARegion *region)
{
  switch (region->regiontype) {
    case RGN_TYPE_HEADER:
    case RGN_TYPE_TOOL_HEADER:
      return TH_HEADER;
    case RGN_TYPE_PREVIEW:
      return TH_PREVIEW_BACK;
    default:
      return TH_BACK;
  }
}

void ED_region_clear(const bContext *C, const ARegion *region, const int /*ThemeColorID*/ colorid)
{
  if (region->overlap) {
    /* view should be in pixelspace */
    ui::view2d_view_restore(C);

    float back[4];
    ui::theme::get_color_4fv(colorid, back);
    GPU_clear_color(back[3] * back[0], back[3] * back[1], back[3] * back[2], back[3]);
  }
  else {
    ui::theme::frame_buffer_clear(colorid);
  }
}

static void region_clear_fully_transparent(const bContext *C)
{
  /* view should be in pixelspace */
  ui::view2d_view_restore(C);

  GPU_clear_color(0, 0, 0, 0);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Panels
 * \{ */

BLI_INLINE bool streq_array_any(const char *s, const char *arr[])
{
  for (uint i = 0; arr[i]; i++) {
    if (STREQ(arr[i], s)) {
      return true;
    }
  }
  return false;
}

/**
 * Builds the panel layout for the input \a panel or type \a pt.
 *
 * \param panel: The panel to draw. Can be null,
 * in which case a panel with the type of \a pt will be created.
 * \param unique_panel_str: A unique identifier for the name of the \a ui::Block
 * associated with the panel. Used when the panel is an instanced panel so a unique identifier is
 * needed to find the correct old \a ui::Block, and nullptr otherwise.
 */
static bool g_show_addons_in_view3d_sidebar = false;

bool ED_view3d_sidebar_show_addons_get()
{
  return g_show_addons_in_view3d_sidebar;
}

void ED_view3d_sidebar_show_addons_set(bool value)
{
  g_show_addons_in_view3d_sidebar = value;
}

/* -------------------------------------------------------------------- */
/** \name View3D Add-ons Tab Configuration (Custom Categories & Sort)
 * \{ */

struct View3DAddonsMenuConfig {
  bool loaded = false;
  bool manage_open = false;
  View3DAddonsSortMode sort_mode = View3DAddonsSortMode::NameAsc;
  Vector<std::string> custom_categories;
  /* normalized original category key -> custom category display name */
  std::map<std::string, std::string> cat_assignments;
  /* (normalized key, display name) refreshed each layout pass */
  Vector<std::pair<std::string, std::string>> discovered_orig_cats;
};

static View3DAddonsMenuConfig g_addons_cfg;

static std::string addon_trim_str(const std::string &s)
{
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
    b++;
  }
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
    e--;
  }
  return s.substr(b, e - b);
}

static std::string normalize_addon_cat_key(const std::string &s)
{
  std::string trimmed = addon_trim_str(s);
  std::string out;
  out.reserve(trimmed.size());
  for (unsigned char ch : trimmed) {
    out.push_back(char(std::tolower(ch)));
  }
  return out;
}

static bool addon_strings_iequals(const char *a, const std::string &b)
{
  return normalize_addon_cat_key(a ? std::string(a) : std::string()) == normalize_addon_cat_key(b);
}

static bool addon_name_less(const std::string &a, const std::string &b, bool desc)
{
  const std::string ka = normalize_addon_cat_key(a);
  const std::string kb = normalize_addon_cat_key(b);
  if (ka != kb) {
    return desc ? (ka > kb) : (ka < kb);
  }
  return desc ? (a > b) : (a < b);
}

static std::string addon_json_escape(const std::string &s)
{
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\\') {
      out += "\\\\";
    }
    else if (c == '"') {
      out += "\\\"";
    }
    else if (c == '\n') {
      out += "\\n";
    }
    else if (c == '\r') {
      out += "\\r";
    }
    else if (c == '\t') {
      out += "\\t";
    }
    else {
      out.push_back(c);
    }
  }
  return out;
}

static bool addon_json_parse_string(const std::string &src, size_t &pos, std::string &r_out)
{
  if (pos >= src.size() || src[pos] != '"') {
    return false;
  }
  pos++;
  r_out.clear();
  while (pos < src.size()) {
    char c = src[pos++];
    if (c == '"') {
      return true;
    }
    if (c == '\\' && pos < src.size()) {
      char e = src[pos++];
      switch (e) {
        case '\\':
          r_out.push_back('\\');
          break;
        case '"':
          r_out.push_back('"');
          break;
        case 'n':
          r_out.push_back('\n');
          break;
        case 'r':
          r_out.push_back('\r');
          break;
        case 't':
          r_out.push_back('\t');
          break;
        default:
          r_out.push_back(e);
          break;
      }
    }
    else {
      r_out.push_back(c);
    }
  }
  return false;
}

static void addon_json_skip_ws(const std::string &src, size_t &pos)
{
  while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) {
    pos++;
  }
}

static std::string addon_menu_config_path()
{
  const std::optional<std::string> cfg_dir = BKE_appdir_folder_id_create(BLENDER_USER_CONFIG,
                                                                         nullptr);
  if (!cfg_dir.has_value() || cfg_dir->empty()) {
    return {};
  }
  char path[FILE_MAX];
  BLI_path_join(path, sizeof(path), cfg_dir->c_str(), "du_addons_menu.json");
  return std::string(path);
}

static void addon_menu_config_save()
{
  const std::string path = addon_menu_config_path();
  if (path.empty()) {
    return;
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return;
  }
  out << "{\n";
  out << "  \"sort_mode\": " << int(g_addons_cfg.sort_mode) << ",\n";
  out << "  \"custom_categories\": [";
  for (int64_t i = 0; i < g_addons_cfg.custom_categories.size(); i++) {
    if (i > 0) {
      out << ", ";
    }
    out << "\"" << addon_json_escape(g_addons_cfg.custom_categories[i]) << "\"";
  }
  out << "],\n";
  out << "  \"cat_assignments\": {\n";
  size_t idx = 0;
  for (const auto &kv : g_addons_cfg.cat_assignments) {
    out << "    \"" << addon_json_escape(kv.first) << "\": \"" << addon_json_escape(kv.second)
        << "\"";
    if (++idx < g_addons_cfg.cat_assignments.size()) {
      out << ",";
    }
    out << "\n";
  }
  out << "  }\n";
  out << "}\n";
}

static void addon_menu_config_ensure_loaded()
{
  if (g_addons_cfg.loaded) {
    return;
  }
  g_addons_cfg.loaded = true;

  const std::string path = addon_menu_config_path();
  if (path.empty()) {
    return;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return;
  }
  std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  size_t pos = 0;
  addon_json_skip_ws(src, pos);
  if (pos >= src.size() || src[pos] != '{') {
    return;
  }
  pos++;
  while (pos < src.size()) {
    addon_json_skip_ws(src, pos);
    if (pos < src.size() && src[pos] == '}') {
      break;
    }
    std::string key;
    if (!addon_json_parse_string(src, pos, key)) {
      break;
    }
    addon_json_skip_ws(src, pos);
    if (pos >= src.size() || src[pos] != ':') {
      break;
    }
    pos++;
    addon_json_skip_ws(src, pos);

    if (key == "sort_mode") {
      int mode = 1;
      char *endp = nullptr;
      mode = int(std::strtol(src.c_str() + pos, &endp, 10));
      if (endp != src.c_str() + pos) {
        pos = size_t(endp - src.c_str());
        if (mode >= int(View3DAddonsSortMode::Manual) &&
            mode <= int(View3DAddonsSortMode::NameDesc))
        {
          g_addons_cfg.sort_mode = static_cast<View3DAddonsSortMode>(mode);
        }
      }
    }
    else if (key == "custom_categories" && pos < src.size() && src[pos] == '[') {
      pos++;
      std::set<std::string> seen;
      while (pos < src.size()) {
        addon_json_skip_ws(src, pos);
        if (pos < src.size() && src[pos] == ']') {
          pos++;
          break;
        }
        std::string val;
        if (!addon_json_parse_string(src, pos, val)) {
          break;
        }
        val = addon_trim_str(val);
        const std::string nk = normalize_addon_cat_key(val);
        if (!nk.empty() && seen.insert(nk).second) {
          g_addons_cfg.custom_categories.append(val);
        }
        addon_json_skip_ws(src, pos);
        if (pos < src.size() && src[pos] == ',') {
          pos++;
        }
      }
    }
    else if (key == "cat_assignments" && pos < src.size() && src[pos] == '{') {
      pos++;
      while (pos < src.size()) {
        addon_json_skip_ws(src, pos);
        if (pos < src.size() && src[pos] == '}') {
          pos++;
          break;
        }
        std::string k, v;
        if (!addon_json_parse_string(src, pos, k)) {
          break;
        }
        addon_json_skip_ws(src, pos);
        if (pos >= src.size() || src[pos] != ':') {
          break;
        }
        pos++;
        addon_json_skip_ws(src, pos);
        if (!addon_json_parse_string(src, pos, v)) {
          break;
        }
        const std::string nk = normalize_addon_cat_key(k);
        const std::string tv = addon_trim_str(v);
        if (!nk.empty() && !tv.empty()) {
          g_addons_cfg.cat_assignments[nk] = tv;
        }
        addon_json_skip_ws(src, pos);
        if (pos < src.size() && src[pos] == ',') {
          pos++;
        }
      }
    }
    else {
      /* Skip unknown primitive/string cleanly. */
      if (pos < src.size() && src[pos] == '"') {
        std::string tmp;
        addon_json_parse_string(src, pos, tmp);
      }
      else {
        while (pos < src.size() && src[pos] != ',' && src[pos] != '}') {
          pos++;
        }
      }
    }
    addon_json_skip_ws(src, pos);
    if (pos < src.size() && src[pos] == ',') {
      pos++;
    }
  }
}

static bool addon_has_custom_category(const std::string &name, std::string *r_canonical = nullptr)
{
  const std::string nk = normalize_addon_cat_key(name);
  if (nk.empty()) {
    return false;
  }
  for (const std::string &c : g_addons_cfg.custom_categories) {
    if (normalize_addon_cat_key(c) == nk) {
      if (r_canonical != nullptr) {
        *r_canonical = c;
      }
      return true;
    }
  }
  return false;
}

View3DAddonsSortMode ED_view3d_addons_sort_mode_get()
{
  addon_menu_config_ensure_loaded();
  return g_addons_cfg.sort_mode;
}

void ED_view3d_addons_sort_cycle()
{
  addon_menu_config_ensure_loaded();
  if (g_addons_cfg.sort_mode == View3DAddonsSortMode::NameAsc) {
    g_addons_cfg.sort_mode = View3DAddonsSortMode::NameDesc;
  }
  else {
    g_addons_cfg.sort_mode = View3DAddonsSortMode::NameAsc;
  }
  addon_menu_config_save();
}

void ED_view3d_addons_manage_toggle()
{
  addon_menu_config_ensure_loaded();
  g_addons_cfg.manage_open = !g_addons_cfg.manage_open;
}

bool ED_view3d_addons_category_add(const char *name)
{
  addon_menu_config_ensure_loaded();
  const std::string trimmed = addon_trim_str(name ? std::string(name) : std::string());
  if (trimmed.empty() || addon_has_custom_category(trimmed)) {
    return false;
  }
  g_addons_cfg.custom_categories.append(trimmed);
  addon_menu_config_save();
  return true;
}

bool ED_view3d_addons_category_rename(const char *old_name, const char *new_name)
{
  addon_menu_config_ensure_loaded();
  const std::string old_key = normalize_addon_cat_key(old_name ? std::string(old_name) :
                                                                 std::string());
  const std::string new_trim = addon_trim_str(new_name ? std::string(new_name) : std::string());
  const std::string new_key = normalize_addon_cat_key(new_trim);
  if (old_key.empty() || new_key.empty()) {
    return false;
  }
  if (old_key != new_key && addon_has_custom_category(new_trim)) {
    return false;
  }
  bool found = false;
  for (std::string &c : g_addons_cfg.custom_categories) {
    if (normalize_addon_cat_key(c) == old_key) {
      c = new_trim;
      found = true;
      break;
    }
  }
  if (!found) {
    return false;
  }
  for (auto &kv : g_addons_cfg.cat_assignments) {
    if (normalize_addon_cat_key(kv.second) == old_key) {
      kv.second = new_trim;
    }
  }
  addon_menu_config_save();
  return true;
}

bool ED_view3d_addons_category_delete(const char *name)
{
  addon_menu_config_ensure_loaded();
  const std::string key = normalize_addon_cat_key(name ? std::string(name) : std::string());
  if (key.empty()) {
    return false;
  }
  int64_t remove_idx = -1;
  for (int64_t i = 0; i < g_addons_cfg.custom_categories.size(); i++) {
    if (normalize_addon_cat_key(g_addons_cfg.custom_categories[i]) == key) {
      remove_idx = i;
      break;
    }
  }
  if (remove_idx < 0) {
    return false;
  }
  g_addons_cfg.custom_categories.remove_and_reorder(remove_idx);
  for (auto it = g_addons_cfg.cat_assignments.begin(); it != g_addons_cfg.cat_assignments.end();) {
    if (normalize_addon_cat_key(it->second) == key) {
      it = g_addons_cfg.cat_assignments.erase(it);
    }
    else {
      ++it;
    }
  }
  addon_menu_config_save();
  return true;
}

bool ED_view3d_addons_category_assign(const char *source_cat_key, const char *target_cat)
{
  addon_menu_config_ensure_loaded();
  const std::string src_key = normalize_addon_cat_key(
      source_cat_key ? std::string(source_cat_key) : std::string());
  if (src_key.empty()) {
    return false;
  }
  const std::string target_trim = addon_trim_str(target_cat ? std::string(target_cat) :
                                                              std::string());
  if (target_trim.empty()) {
    g_addons_cfg.cat_assignments.erase(src_key);
    addon_menu_config_save();
    return true;
  }
  std::string canonical;
  if (!addon_has_custom_category(target_trim, &canonical)) {
    return false;
  }
  g_addons_cfg.cat_assignments[src_key] = canonical;
  addon_menu_config_save();
  return true;
}

static std::string addon_fallback_panel_label(const PanelType *pt)
{
  if (pt == nullptr) {
    return {};
  }
  std::string id = pt->idname;
  const size_t pt_pos = id.find("_PT_");
  if (pt_pos != std::string::npos) {
    id = id.substr(pt_pos + 4);
  }
  std::string out;
  out.reserve(id.size());
  bool cap = true;
  for (unsigned char ch : id) {
    if (ch == '_') {
      if (!out.empty() && out.back() != ' ') {
        out.push_back(' ');
      }
      cap = true;
    }
    else {
      out.push_back(cap ? char(std::toupper(ch)) : char(std::tolower(ch)));
      cap = false;
    }
  }
  out = addon_trim_str(out);
  return out.empty() ? std::string(pt->idname) : out;
}

static void addon_assign_menu_cb(bContext * /*C*/, ui::Layout *layout, void *arg)
{
  const char *src_key = static_cast<const char *>(arg);
  if (src_key == nullptr) {
    return;
  }
  auto it = g_addons_cfg.cat_assignments.find(std::string(src_key));
  const std::string current = (it != g_addons_cfg.cat_assignments.end()) ? it->second :
                                                                           std::string();

  PointerRNA op_def = layout->op("BUTTONS_OT_addons_category_assign",
                                 "Default (Original)",
                                 current.empty() ? ICON_CHECKMARK : ICON_NONE);
  RNA_string_set(&op_def, "source_category", src_key);
  RNA_string_set(&op_def, "target_category", "");

  if (!g_addons_cfg.custom_categories.is_empty()) {
    layout->separator();
    for (const std::string &cat : g_addons_cfg.custom_categories) {
      const bool active = (!current.empty() &&
                           normalize_addon_cat_key(current) == normalize_addon_cat_key(cat));
      PointerRNA op_ptr = layout->op("BUTTONS_OT_addons_category_assign",
                                     cat,
                                     active ? ICON_CHECKMARK : ICON_NONE);
      RNA_string_set(&op_ptr, "source_category", src_key);
      RNA_string_set(&op_ptr, "target_category", cat.c_str());
    }
  }
}

static void addons_toolbar_panel_draw(const bContext * /*C*/, Panel *panel)
{
  ui::Layout &layout = *panel->layout;

  ui::Layout &row = layout.row(true);
  const View3DAddonsSortMode sort_mode = g_addons_cfg.sort_mode;
  const char *sort_label = (sort_mode == View3DAddonsSortMode::NameDesc) ?
                               "Z-A" :
                               ((sort_mode == View3DAddonsSortMode::NameAsc) ? "A-Z" : "Sort");
  const int sort_icon = (sort_mode == View3DAddonsSortMode::NameDesc) ?
                            ICON_SORT_DESC :
                            ((sort_mode == View3DAddonsSortMode::NameAsc) ? ICON_SORT_ASC :
                                                                            ICON_SORTALPHA);
  row.op("BUTTONS_OT_addons_sort_cycle", sort_label, sort_icon);
  row.op("BUTTONS_OT_addons_category_add", "Category", ICON_ADD);
  row.op("BUTTONS_OT_addons_manage_toggle",
         "",
         g_addons_cfg.manage_open ? ICON_DISCLOSURE_TRI_DOWN : ICON_COLLAPSEMENU);

  if (!g_addons_cfg.manage_open) {
    return;
  }

  ui::Layout &box = layout.box();
  ui::Layout &col = box.column(false);
  col.label("Custom Categories", ICON_FILE_FOLDER);
  if (g_addons_cfg.custom_categories.is_empty()) {
    col.label("None yet - click '+ Category' above", ICON_INFO);
  }
  else {
    for (const std::string &cat : g_addons_cfg.custom_categories) {
      ui::Layout &crow = col.row(true);
      crow.label(cat, ICON_BLANK1);
      PointerRNA ren_ptr = crow.op("BUTTONS_OT_addons_category_rename", "", ICON_GREASEPENCIL);
      RNA_string_set(&ren_ptr, "old_name", cat.c_str());
      RNA_string_set(&ren_ptr, "new_name", cat.c_str());
      PointerRNA del_ptr = crow.op("BUTTONS_OT_addons_category_delete", "", ICON_TRASH);
      RNA_string_set(&del_ptr, "name", cat.c_str());
    }

    if (!g_addons_cfg.discovered_orig_cats.is_empty()) {
      col.separator();
      col.label("Assign Add-ons", ICON_PLUGIN);
      for (const auto &orig : g_addons_cfg.discovered_orig_cats) {
        ui::Layout &arow = col.row(true);
        ui::Layout &split = arow.split(0.5f, true);
        split.label(orig.second, ICON_NONE);
        auto ait = g_addons_cfg.cat_assignments.find(orig.first);
        std::string cur_label = (ait != g_addons_cfg.cat_assignments.end()) ? ait->second :
                                                                              "Default";
        split.menu_fn_argN_free(
            cur_label, ICON_NONE, addon_assign_menu_cb, BLI_strdup(orig.first.c_str()));
      }
    }
  }
}

static PanelType *get_addons_toolbar_panel_type()
{
  static std::unique_ptr<PanelType> pt;
  if (!pt) {
    pt = std::make_unique<PanelType>();
    STRNCPY_UTF8(pt->idname, "PROP_PT_A_TOOLBAR");
    STRNCPY_UTF8(pt->label, "");
    STRNCPY_UTF8(pt->context, "addons");
    pt->space_type = SPACE_PROPERTIES;
    pt->region_type = RGN_TYPE_WINDOW;
    pt->flag = PANEL_TYPE_NO_HEADER;
    pt->draw = addons_toolbar_panel_draw;
  }
  return pt.get();
}

static void addons_empty_custom_cat_draw(const bContext * /*C*/, Panel *panel)
{
  panel->layout->label("Empty - assign add-ons in Manage", ICON_INFO);
}

/** \} */

static bool is_builtin_view3d_sidebar_category(const char *category)
{
  if (category == nullptr || category[0] == '\0') {
    return true;
  }
  return ELEM(true,
              STREQ(category, "Item"),
              STREQ(category, "Tool"),
              STREQ(category, "View"));
}

struct ScopedDrawAreaRegion {
  bContext *C = nullptr;
  ScrArea *prev_area = nullptr;
  ARegion *prev_region = nullptr;

  ScopedDrawAreaRegion(const bContext *C_in, ScrArea *area, ARegion *region)
  {
    if (area != nullptr) {
      C = const_cast<bContext *>(C_in);
      prev_area = CTX_wm_area(C);
      prev_region = CTX_wm_region(C);
      CTX_wm_area_set(C, area);
      CTX_wm_region_set(C, region);
    }
  }

  ~ScopedDrawAreaRegion()
  {
    if (C != nullptr) {
      CTX_wm_area_set(C, prev_area);
      CTX_wm_region_set(C, prev_region);
    }
  }
};

static void find_primary_view3d_area_region(const bContext *C,
                                            ScrArea **r_area,
                                            ARegion **r_region)
{
  *r_area = nullptr;
  *r_region = nullptr;
  wmWindow *win = CTX_wm_window(C);
  if (win == nullptr) {
    return;
  }
  bScreen *screen = WM_window_get_active_screen(win);
  if (screen == nullptr) {
    return;
  }
  int best_pixels = -1;
  for (ScrArea &sa : screen->areabase) {
    if (sa.spacetype != SPACE_VIEW3D) {
      continue;
    }
    ARegion *win_reg = BKE_area_find_region_type(&sa, RGN_TYPE_WINDOW);
    if (win_reg == nullptr) {
      continue;
    }
    const int pixels = BLI_rcti_size_x(&sa.totrct) * BLI_rcti_size_y(&sa.totrct);
    if (pixels > best_pixels) {
      best_pixels = pixels;
      *r_area = &sa;
      *r_region = win_reg;
    }
  }
}

static PanelType *get_or_create_addon_category_panel_type(const std::string &cat_name,
                                                          bool is_custom = false,
                                                          bool is_empty = false)
{
  static std::map<std::string, std::unique_ptr<PanelType>> cache;
  const std::string cache_key = (is_custom ? std::string("custom:") : std::string("orig:")) +
                                normalize_addon_cat_key(cat_name);
  auto it = cache.find(cache_key);
  if (it != cache.end()) {
    STRNCPY_UTF8(it->second->label, cat_name.c_str());
    it->second->draw = (is_custom && is_empty) ? addons_empty_custom_cat_draw : nullptr;
    return it->second.get();
  }
  auto pt = std::make_unique<PanelType>();
  const size_t h = std::hash<std::string>{}(cache_key);
  std::string safe;
  safe.reserve(24);
  for (unsigned char ch : cat_name) {
    if (std::isalnum(ch)) {
      safe.push_back(char(ch));
    }
    else if (ch == ' ' || ch == '_' || ch == '-') {
      safe.push_back('_');
    }
    if (safe.size() >= 24) {
      break;
    }
  }
  SNPRINTF_UTF8(pt->idname, "PROP_PT_A_%08x_%s", uint(h & 0xFFFFFFFFu), safe.c_str());
  STRNCPY_UTF8(pt->label, cat_name.c_str());
  STRNCPY_UTF8(pt->context, "addons");
  pt->space_type = SPACE_PROPERTIES;
  pt->region_type = RGN_TYPE_WINDOW;
  pt->flag = PANEL_TYPE_DEFAULT_CLOSED;
  pt->draw = (is_custom && is_empty) ? addons_empty_custom_cat_draw : nullptr;
  PanelType *raw = pt.get();
  cache.emplace(cache_key, std::move(pt));
  return raw;
}

static void ed_panel_draw(const bContext *C,
                          ARegion *region,
                          ListBaseT<Panel> *lb,
                          PanelType *pt,
                          Panel *panel,
                          int w,
                          int em,
                          char *unique_panel_str,
                          const char *search_filter,
                          wm::OpCallContext op_context,
                          ScrArea *draw_ctx_area = nullptr,
                          ARegion *draw_ctx_region = nullptr)
{
  const uiStyle *style = ui::style_get_dpi();

  /* Draw panel. */
  char block_name[BKE_ST_MAXNAME + INSTANCED_PANEL_UNIQUE_STR_SIZE];
  if (unique_panel_str) {
    /* Instanced panels should have already been added at this point. */
    BLI_string_join(block_name, sizeof(block_name), pt->idname, unique_panel_str);
  }
  else {
    STRNCPY_UTF8(block_name, pt->idname);
  }
  ui::Block *block = block_begin(C, region, block_name, ui::EmbossType::Emboss);

  bool open;
  panel = panel_begin(region, lb, block, pt, panel, &open);
  panel->runtime->layout_panels.clear();

  const bool search_filter_active = search_filter != nullptr && search_filter[0] != '\0';

  /* bad fixed values */
  int2 co = {0, 0};
  int h = 0;
  int headerend = w - UI_UNIT_X;

  ui::panel_header_buttons_begin(panel);
  if (pt->draw_header_preset && !(pt->flag & PANEL_TYPE_NO_HEADER)) {
    /* for preset menu */
    panel->layout = &ui::block_layout(block,
                                      ui::LayoutDirection::Horizontal,
                                      ui::LayoutType::Header,
                                      0,
                                      (UI_UNIT_Y * 1.1f) + style->panelspace,
                                      UI_UNIT_Y,
                                      1,
                                      0,
                                      style);

    panel->layout->operator_context_set(op_context);

    {
      ScopedDrawAreaRegion scoped_ctx(C, draw_ctx_area, draw_ctx_region);
      pt->draw_header_preset(C, panel);
    }

    block_apply_search_filter(block, search_filter);
    co = ui::block_layout_resolve(block);
    block_translate(block, headerend - co.x, 0);
    panel->layout = nullptr;
  }

  if (pt->draw_header && !(pt->flag & PANEL_TYPE_NO_HEADER)) {
    int labelx, labely;
    panel_label_offset(block, &labelx, &labely);

    /* Unusual case: Use expanding layout (buttons stretch to available width). */
    if (pt->flag & PANEL_TYPE_HEADER_EXPAND) {
      ui::Layout &layout = ui::block_layout(block,
                                            ui::LayoutDirection::Vertical,
                                            ui::LayoutType::Panel,
                                            labelx,
                                            labely,
                                            headerend - 2 * style->panelspace,
                                            1,
                                            0,
                                            style);
      panel->layout = &layout.row(false);
    }
    /* Regular case: Normal panel with fixed size buttons. */
    else {
      panel->layout = &ui::block_layout(block,
                                        ui::LayoutDirection::Horizontal,
                                        ui::LayoutType::Header,
                                        labelx,
                                        labely,
                                        UI_UNIT_Y,
                                        1,
                                        0,
                                        style);
    }

    panel->layout->operator_context_set(op_context);

    {
      ScopedDrawAreaRegion scoped_ctx(C, draw_ctx_area, draw_ctx_region);
      pt->draw_header(C, panel);
    }

    block_apply_search_filter(block, search_filter);
    co = ui::block_layout_resolve(block);
    panel->labelofs = co.x - labelx;
    panel->layout = nullptr;
  }
  else {
    panel->labelofs = 0;
  }
  ui::panel_header_buttons_end(panel);

  if (open || search_filter_active) {
    ui::LayoutType panelContext;

    /* panel context can either be toolbar region or normal panels region */
    if (pt->flag & PANEL_TYPE_LAYOUT_VERT_BAR) {
      panelContext = ui::LayoutType::VerticalBar;
    }
    else if (region->regiontype == RGN_TYPE_TOOLS) {
      panelContext = ui::LayoutType::Toolbar;
    }
    else {
      panelContext = ui::LayoutType::Panel;
    }

    panel->layout = &ui::block_layout(
        block,
        ui::LayoutDirection::Vertical,
        panelContext,
        (pt->flag & PANEL_TYPE_LAYOUT_VERT_BAR) ? 0 : style->panelspace,
        0,
        (pt->flag & PANEL_TYPE_LAYOUT_VERT_BAR) ? 0 : w - 2 * style->panelspace,
        em,
        0,
        style);

    panel->layout->operator_context_set(op_context);

    {
      ScopedDrawAreaRegion scoped_ctx(C, draw_ctx_area, draw_ctx_region);
      pt->draw(C, panel);
    }

    const bool ends_with_layout_panel_header = uiLayoutEndsWithPanelHeader(*panel->layout);

    block_apply_search_filter(block, search_filter);
    co = ui::block_layout_resolve(block);
    panel->layout = nullptr;

    if (co.y != 0) {
      h = -co.y;
      h += style->panelspace;
      if (!ends_with_layout_panel_header) {
        /* Last layout panel header ends together with the panel. */
        h += style->panelspace;
      }
    }
  }

  block_end(C, block, true);

  /* Draw child panels. */
  if (open || search_filter_active) {
    for (LinkData &link : pt->children) {
      PanelType *child_pt = static_cast<PanelType *>(link.data);
      Panel *child_panel = ui::panel_find_by_type(&panel->children, child_pt);

      bool child_poll_ok = (child_pt->draw != nullptr);
      if (child_poll_ok && child_pt->poll) {
        ScopedDrawAreaRegion scoped_ctx(C, draw_ctx_area, draw_ctx_region);
        child_poll_ok = child_pt->poll(C, child_pt);
      }
      if (child_poll_ok) {
        ed_panel_draw(C,
                      region,
                      &panel->children,
                      child_pt,
                      child_panel,
                      w,
                      em,
                      unique_panel_str,
                      search_filter,
                      op_context,
                      draw_ctx_area,
                      draw_ctx_region);
      }
    }
  }

  ui::panel_end(panel, w, h);
}

/**
 * Check whether a panel should be added to the region's panel layout.
 */
static bool panel_add_check(const bContext *C,
                            const WorkSpace *workspace,
                            const char *contexts[],
                            const char *category_override,
                            PanelType *panel_type)
{
  /* Only add top level panels. */
  if (panel_type->parent) {
    return false;
  }
  /* Hide third-party add-on categories from 3D View Sidebar when consolidated into Properties. */
  {
    ScrArea *cur_area = CTX_wm_area(C);
    ARegion *cur_region = CTX_wm_region(C);
    if (cur_area && cur_area->spacetype == SPACE_VIEW3D && cur_region &&
        cur_region->regiontype == RGN_TYPE_UI && category_override == nullptr &&
        !g_show_addons_in_view3d_sidebar)
    {
      if (!is_builtin_view3d_sidebar_category(panel_type->category)) {
        return false;
      }
    }
  }
  /* Check the category override first. */
  if (category_override) {
    if (!STREQ(panel_type->category, category_override)) {
      return false;
    }
  }

  /* Verify context. */
  if (contexts != nullptr && panel_type->context[0]) {
    if (!streq_array_any(panel_type->context, contexts)) {
      return false;
    }
  }

  /* If we're tagged, only use compatible. */
  if (panel_type->owner_id[0]) {
    if (!BKE_workspace_owner_id_check(workspace, panel_type->owner_id)) {
      return false;
    }
  }

  if (panel_type->draw) [[likely]] {
    if (panel_type->poll && !panel_type->poll(C, panel_type)) {
      return false;
    }
  }

  return true;
}

static const char *region_panels_collect_categories(ARegion *region,
                                                    LinkNode *panel_types_stack,
                                                    bool *use_categories)
{
  ui::panel_category_clear_all(region);

  /* gather unique categories */
  for (LinkNode *pt_link = panel_types_stack; pt_link; pt_link = pt_link->next) {
    PanelType *pt = static_cast<PanelType *>(pt_link->link);
    if (pt->category[0]) {
      if (!ui::panel_category_find(region, pt->category)) {
        ui::panel_category_add(region, pt->category, pt->icon);
      }
    }
  }

  if (ui::panel_category_is_visible(region)) {
    return ui::panel_category_active_get(region, true);
  }

  *use_categories = false;
  return nullptr;
}

static int panel_draw_width_from_max_width_get(const ARegion *region,
                                               const PanelType *panel_type,
                                               const int max_width)
{
  /* With a background, we want some extra padding. */
  return ui::panel_should_show_background(region, panel_type) ?
             max_width - round_fl_to_int(UI_PANEL_MARGIN_X * 2.0f) :
             max_width;
}

void side_region_property_search(const bContext *C, ARegion *region);

static void side_region_search_move_next_category_with_result(const bContext *C, ARegion *region)
{
  if (!BKE_region_panel_categories_search_filter_visible(region)) {
    return;
  }
  if (!bool(region->flag & RGN_FLAG_SEARCH_FILTER_UPDATE)) {
    return;
  }
  if (region->runtime->search_filter == "") {
    return;
  }
  if (!region->runtime->category) {
    return;
  }
  if (region->runtime->categories_search_match.contains(StringRefNull(region->runtime->category)))
  {
    return;
  }
  const char *next_active = nullptr;
  const char *first_active = nullptr;
  bool found_active = false;
  for (PanelCategoryDyn &pc_dyn : region->runtime->panels_category) {
    found_active = found_active || STREQ(pc_dyn.idname, region->runtime->category);
    const bool has_match = region->runtime->categories_search_match.contains(pc_dyn.idname);
    if (has_match && !first_active) {
      first_active = pc_dyn.idname;
    }
    if (has_match && found_active) {
      next_active = pc_dyn.idname;
      break;
    }
  }

  if (next_active) {
    ui::panel_category_active_set(region, next_active);
    ui::panel_category_show_tab(*C, region, next_active);
  }
  else if (first_active) {
    ui::panel_category_active_set(region, first_active);
    ui::panel_category_show_tab(*C, region, first_active);
  }
}

void ED_region_panels_layout_ex(const bContext *C,
                                ARegion *region,
                                ListBaseT<PanelType> *paneltypes,
                                wm::OpCallContext op_context,
                                const char *contexts[],
                                const char *category_override)
{

  side_region_property_search(C, region);

  /* collect panels to draw */
  WorkSpace *workspace = CTX_wm_workspace(C);
  LinkNode *panel_types_stack = nullptr;
  for (PanelType &pt : paneltypes->items_reversed()) {
    if (panel_add_check(C, workspace, contexts, category_override, &pt)) {
      BLI_linklist_prepend_alloca(&panel_types_stack, &pt);
    }
  }

  region->runtime->category = nullptr;

  ScrArea *area = CTX_wm_area(C);
  View2D *v2d = &region->v2d;

  bool use_categories = (category_override == nullptr) &&
                        BKE_regiontype_uses_categories(region->runtime->type);
  bool use_category_tabs = (category_override == nullptr) &&
                           BKE_regiontype_uses_category_tabs(region->runtime->type);
  /* offset panels for small vertical tab area */
  const char *category = nullptr;
  const int category_tabs_width = UI_PANEL_CATEGORY_MARGIN_WIDTH;
  int margin_x = 0;
  const bool region_layout_based = region->flag & RGN_FLAG_DYNAMIC_SIZE;
  bool update_tot_size = true;

  /* only allow scrolling in vertical direction */
  v2d->keepofs |= V2D_LOCKOFS_X | V2D_KEEPOFS_Y;
  v2d->keepofs &= ~(V2D_LOCKOFS_Y | V2D_KEEPOFS_X);
  v2d->scroll &= ~V2D_SCROLL_BOTTOM;

  if (region->alignment & RGN_ALIGN_LEFT) {
    region->v2d.scroll &= ~V2D_SCROLL_RIGHT;
    region->v2d.scroll |= V2D_SCROLL_LEFT;
  }
  else {
    region->v2d.scroll &= ~V2D_SCROLL_LEFT;
    region->v2d.scroll |= V2D_SCROLL_RIGHT;
  }

  /* collect categories */
  if (use_categories) {
    category = region_panels_collect_categories(region, panel_types_stack, &use_categories);
    if (!use_categories) {
      use_category_tabs = false;
    }
  }
  if (use_category_tabs) {
    margin_x = category_tabs_width;
  }

  const int max_panel_width = round_fl_to_int(BLI_rctf_size_x(&v2d->cur)) - margin_x;
  /* Works out to 10 * UI_UNIT_X or 20 * UI_UNIT_X. */
  const int em = (region->runtime->type->prefsizex) ? 10 : 20;

  /* create panels */
  ui::panels_begin(C, region);

  /* Get search string for property search. */
  const char *search_filter = ED_area_region_search_filter_get(area, region);

  /* set view2d view matrix  - block_begin() stores it */
  ui::view2d_view_ortho(v2d);

  bool has_instanced_panel = false;
  for (LinkNode *pt_link = panel_types_stack; pt_link; pt_link = pt_link->next) {
    PanelType *pt = static_cast<PanelType *>(pt_link->link);

    if (pt->flag & PANEL_TYPE_INSTANCED) {
      has_instanced_panel = true;
      continue;
    }
    Panel *panel = ui::panel_find_by_type(&region->panels, pt);

    if (use_categories && pt->category[0] && !STREQ(category, pt->category)) {
      if ((panel == nullptr) || ((panel->flag & PNL_PIN) == 0)) {
        continue;
      }
    }
    const int width = panel_draw_width_from_max_width_get(region, pt, max_panel_width);

    if (panel && ui::panel_is_dragging(panel)) {
      /* Prevent View2d.tot rectangle size changes while dragging panels. */
      update_tot_size = false;
    }

    ed_panel_draw(
        C, region, &region->panels, pt, panel, width, em, nullptr, search_filter, op_context);
  }

  /* Draw "poly-instantiated" panels that don't have a 1 to 1 correspondence with their types. */
  if (has_instanced_panel) {
    for (Panel &panel : region->panels) {
      if (panel.type == nullptr) {
        continue; /* Some panels don't have a type. */
      }
      if (!(panel.type->flag & PANEL_TYPE_INSTANCED)) {
        continue;
      }
      if (use_categories && panel.type->category[0] && !STREQ(category, panel.type->category)) {
        continue;
      }
      if (!panel_add_check(C, workspace, contexts, category_override, panel.type)) {
        continue;
      }

      const int width = panel_draw_width_from_max_width_get(region, panel.type, max_panel_width);

      if (ui::panel_is_dragging(&panel)) {
        /* Prevent View2d.tot rectangle size changes while dragging panels. */
        update_tot_size = false;
      }

      /* Use a unique identifier for instanced panels, otherwise an old block for a different
       * panel of the same type might be found. */
      char unique_panel_str[INSTANCED_PANEL_UNIQUE_STR_SIZE];
      ui::list_panel_unique_str(&panel, unique_panel_str);
      ed_panel_draw(C,
                    region,
                    &region->panels,
                    panel.type,
                    &panel,
                    width,
                    em,
                    unique_panel_str,
                    search_filter,
                    op_context);
    }
  }

  /* align panels and return size */
  int x, y;
  ui::panels_end(C, region, &x, &y);

  if (category && region->runtime->search_filter != "") {
    for (Panel &panel : region->panels) {
      if (ui::panel_is_active(&panel) && ui::panel_matches_search_filter(&panel)) {
        region->runtime->categories_search_match.add(category);
        break;
      }
    }
  }

  /* before setting the view */
  if (region_layout_based) {
    /* XXX, only single panel support at the moment.
     * Can't use x/y values calculated above because they're not using the real height of panels,
     * instead they calculate offsets for the next panel to start drawing. */
    Panel *panel = region->panels.last();
    if (panel != nullptr) {
      const int size_dyn[2] = {
          int(UI_UNIT_X * (ui::panel_is_closed(panel) ? 8 : 14) / UI_SCALE_FAC),
          int(ui::panel_size_y(panel) / UI_SCALE_FAC),
      };
      /* region size is layout based and needs to be updated */
      if ((region->sizex != size_dyn[0]) || (region->sizey != size_dyn[1])) {
        region->sizex = size_dyn[0];
        region->sizey = size_dyn[1];
        ED_area_tag_region_size_update(area, region);
      }
      y = fabsf(region->sizey * UI_SCALE_FAC - 1);
    }
  }
  else {
    /* We always keep the scroll offset -
     * so the total view gets increased with the scrolled away part. */
    if (v2d->cur.ymax < -FLT_EPSILON) {
      /* Clamp to lower view boundary */
      if (v2d->tot.ymin < -v2d->winy) {
        y = min_ii(y, 0);
      }
      else {
        y = min_ii(y, v2d->cur.ymin);
      }
    }

    y = -y;
  }

  ui::blocklist_update_view_for_buttons(C, &region->runtime->uiblocks);

  if (update_tot_size) {
    /* this also changes the 'cur' */
    ui::view2d_totRect_set(v2d, x, y);
  }

  if (use_categories) {
    region->runtime->category = category;
  }
  side_region_search_move_next_category_with_result(C, region);
  ui::panels_do_after_block_layout_fns(C, region);
}

void ED_region_panels_layout_view3d_addons(const bContext *C, ARegion *region)
{
  addon_menu_config_ensure_loaded();

  ScrArea *area = CTX_wm_area(C);
  View2D *v2d = &region->v2d;
  WorkSpace *workspace = CTX_wm_workspace(C);

  v2d->keepofs |= V2D_LOCKOFS_X | V2D_KEEPOFS_Y;
  v2d->keepofs &= ~(V2D_LOCKOFS_Y | V2D_KEEPOFS_X);
  v2d->scroll &= ~V2D_SCROLL_BOTTOM;
  if (region->alignment & RGN_ALIGN_LEFT) {
    region->v2d.scroll &= ~V2D_SCROLL_RIGHT;
    region->v2d.scroll |= V2D_SCROLL_LEFT;
  }
  else {
    region->v2d.scroll &= ~V2D_SCROLL_LEFT;
    region->v2d.scroll |= V2D_SCROLL_RIGHT;
  }

  ScrArea *v3d_area = nullptr;
  ARegion *v3d_win = nullptr;
  find_primary_view3d_area_region(C, &v3d_area, &v3d_win);

  SpaceType *st_v3d = BKE_spacetype_from_id(SPACE_VIEW3D);
  ARegionType *art_ui = st_v3d ? BKE_regiontype_from_id(st_v3d, RGN_TYPE_UI) : nullptr;

  struct AddonGroup {
    std::string key;
    std::string display_name;
    bool is_custom = false;
    Vector<PanelType *> panels;
    std::set<std::string> seen_idnames;
  };

  std::map<std::string, AddonGroup> groups_by_key;
  std::map<std::string, std::string> orig_cat_display_by_key;

  /* Always include user-created custom categories (even when empty). */
  for (const std::string &custom_name : g_addons_cfg.custom_categories) {
    const std::string ckey = "custom:" + normalize_addon_cat_key(custom_name);
    AddonGroup &grp = groups_by_key[ckey];
    grp.key = ckey;
    grp.display_name = custom_name;
    grp.is_custom = true;
  }

  if (art_ui != nullptr) {
    ScopedDrawAreaRegion scoped_ctx(C, v3d_area, v3d_win);
    std::array<const char *, 4> contexts = ED_view3d_buttons_contexts(C);

    for (PanelType &pt : art_ui->paneltypes) {
      if (pt.parent != nullptr || (pt.flag & PANEL_TYPE_INSTANCED)) {
        continue;
      }
      if (is_builtin_view3d_sidebar_category(pt.category)) {
        continue;
      }
      if (pt.context[0] && !streq_array_any(pt.context, contexts.data())) {
        continue;
      }
      if (pt.owner_id[0] && !BKE_workspace_owner_id_check(workspace, pt.owner_id)) {
        continue;
      }
      if (pt.draw && pt.poll && !pt.poll(C, &pt)) {
        continue;
      }

      const std::string orig_display = addon_trim_str(pt.category);
      const std::string orig_key = normalize_addon_cat_key(orig_display);
      if (orig_key.empty()) {
        continue;
      }
      if (orig_cat_display_by_key.find(orig_key) == orig_cat_display_by_key.end()) {
        orig_cat_display_by_key.emplace(orig_key, orig_display);
      }

      /* Route to assigned custom category if present and still valid. */
      std::string target_key;
      bool target_is_custom = false;
      std::string target_display = orig_display;
      auto ait = g_addons_cfg.cat_assignments.find(orig_key);
      if (ait != g_addons_cfg.cat_assignments.end()) {
        std::string canonical;
        if (addon_has_custom_category(ait->second, &canonical)) {
          target_key = "custom:" + normalize_addon_cat_key(canonical);
          target_is_custom = true;
          target_display = canonical;
        }
      }
      if (target_key.empty()) {
        target_key = "orig:" + orig_key;
      }

      AddonGroup &grp = groups_by_key[target_key];
      if (grp.key.empty()) {
        grp.key = target_key;
        grp.display_name = target_display;
        grp.is_custom = target_is_custom;
      }
      if (grp.seen_idnames.insert(std::string(pt.idname)).second) {
        grp.panels.append(&pt);
      }
    }
  }

  /* Update discovered original categories list for the Manage UI. */
  g_addons_cfg.discovered_orig_cats.clear();
  for (const auto &kv : orig_cat_display_by_key) {
    g_addons_cfg.discovered_orig_cats.append({kv.first, kv.second});
  }
  std::sort(g_addons_cfg.discovered_orig_cats.begin(),
            g_addons_cfg.discovered_orig_cats.end(),
            [](const auto &a, const auto &b) { return addon_name_less(a.second, b.second, false); });

  Vector<AddonGroup *> ordered_groups;
  ordered_groups.reserve(groups_by_key.size());
  for (auto &entry : groups_by_key) {
    ordered_groups.append(&entry.second);
  }
  const bool sort_desc = (g_addons_cfg.sort_mode == View3DAddonsSortMode::NameDesc);
  const bool sort_active = (g_addons_cfg.sort_mode != View3DAddonsSortMode::Manual);
  std::sort(ordered_groups.begin(),
            ordered_groups.end(),
            [sort_desc](const AddonGroup *a, const AddonGroup *b) {
              return addon_name_less(a->display_name, b->display_name, sort_desc);
            });

  const int max_panel_width = round_fl_to_int(BLI_rctf_size_x(&v2d->cur));
  const int em = (region->runtime->type->prefsizex) ? 10 : 20;
  bool update_tot_size = true;

  ui::panels_begin(C, region);
  const char *search_filter = ED_area_region_search_filter_get(area, region);
  const bool search_filter_active = (search_filter != nullptr && search_filter[0] != '\0');
  ui::view2d_view_ortho(v2d);

  bool sort_changed = false;
  auto set_sort_order = [&](Panel *p, const int order) {
    if (p != nullptr && p->sortorder != order) {
      p->sortorder = order;
      sort_changed = true;
    }
  };

  /* Pin compact Sort / +Category / Manage toolbar at the very top. */
  {
    PanelType *tb_pt = get_addons_toolbar_panel_type();
    Panel *tb_panel = ui::panel_find_by_type(&region->panels, tb_pt);
    if (tb_panel == nullptr) {
      for (Panel &p : region->panels) {
        if (STREQ(p.panelname, tb_pt->idname)) {
          p.type = tb_pt;
          tb_panel = &p;
          break;
        }
      }
    }
    const int tb_width = panel_draw_width_from_max_width_get(region, tb_pt, max_panel_width);
    ed_panel_draw(C,
                  region,
                  &region->panels,
                  tb_pt,
                  tb_panel,
                  tb_width,
                  em,
                  nullptr,
                  nullptr,
                  wm::OpCallContext::InvokeRegionWin);
    if (Panel *placed_tb = ui::panel_find_by_type(&region->panels, tb_pt)) {
      set_sort_order(placed_tb, 0);
    }
  }

  int top_sort_order = 1;

  for (AddonGroup *grp : ordered_groups) {
    const std::string &cat_name = grp->display_name;
    Vector<PanelType *> &cat_panels = grp->panels;

    /* Count duplicate sibling labels within this category (e.g., HumGen x13). */
    std::map<std::string, int> label_counts;
    for (PanelType *pt : cat_panels) {
      const std::string lk = normalize_addon_cat_key(pt->label);
      label_counts[lk]++;
    }

    auto effective_label = [&](const PanelType *pt) -> std::string {
      const std::string lk = normalize_addon_cat_key(pt->label);
      if (cat_panels.size() > 1 && (lk.empty() || (label_counts[lk] > 1 && lk == normalize_addon_cat_key(cat_name)))) {
        return addon_fallback_panel_label(pt);
      }
      return std::string(pt->label);
    };

    if (sort_active) {
      std::sort(cat_panels.begin(),
                cat_panels.end(),
                [&](const PanelType *a, const PanelType *b) {
                  const std::string la = effective_label(a);
                  const std::string lb = effective_label(b);
                  return addon_name_less(la, lb, sort_desc);
                });
    }

    /* Deduplicate single-panel default categories whose label repeats the category name. */
    if (!grp->is_custom && cat_panels.size() == 1) {
      PanelType *only_pt = cat_panels[0];
      if (only_pt->label[0] != '\0' && addon_strings_iequals(only_pt->label, cat_name)) {
        Panel *direct_panel = ui::panel_find_by_type(&region->panels, only_pt);
        if (direct_panel == nullptr) {
          for (Panel &p : region->panels) {
            if (STREQ(p.panelname, only_pt->idname)) {
              p.type = only_pt;
              direct_panel = &p;
              break;
            }
          }
        }
        const int width = panel_draw_width_from_max_width_get(region, only_pt, max_panel_width);
        if (direct_panel && ui::panel_is_dragging(direct_panel)) {
          update_tot_size = false;
        }
        const int prev_flag = only_pt->flag;
        if (direct_panel == nullptr) {
          only_pt->flag |= PANEL_TYPE_DEFAULT_CLOSED;
        }
        ed_panel_draw(C,
                      region,
                      &region->panels,
                      only_pt,
                      direct_panel,
                      width,
                      em,
                      nullptr,
                      search_filter,
                      wm::OpCallContext::InvokeRegionWin,
                      v3d_area,
                      v3d_win);
        only_pt->flag = prev_flag;
        if (sort_active) {
          set_sort_order(ui::panel_find_by_type(&region->panels, only_pt), top_sort_order++);
        }
        continue;
      }
    }

    PanelType *cat_pt = get_or_create_addon_category_panel_type(
        cat_name, grp->is_custom, cat_panels.is_empty());

    Panel *cat_panel = ui::panel_find_by_type(&region->panels, cat_pt);
    if (cat_panel == nullptr) {
      for (Panel &p : region->panels) {
        if (STREQ(p.panelname, cat_pt->idname)) {
          p.type = cat_pt;
          cat_panel = &p;
          break;
        }
      }
    }

    const int width = panel_draw_width_from_max_width_get(region, cat_pt, max_panel_width);
    if (cat_panel && ui::panel_is_dragging(cat_panel)) {
      update_tot_size = false;
    }

    if (cat_panels.is_empty() && cat_pt->draw != nullptr) {
      ed_panel_draw(C,
                    region,
                    &region->panels,
                    cat_pt,
                    cat_panel,
                    width,
                    em,
                    nullptr,
                    search_filter,
                    wm::OpCallContext::InvokeRegionWin);
      if (sort_active) {
        set_sort_order(ui::panel_find_by_type(&region->panels, cat_pt), top_sort_order++);
      }
      continue;
    }

    ui::Block *block = block_begin(C, region, cat_pt->idname, ui::EmbossType::Emboss);
    bool open = false;
    cat_panel = panel_begin(region, &region->panels, block, cat_pt, cat_panel, &open);
    cat_panel->runtime->layout_panels.clear();
    cat_panel->labelofs = 0;
    if (sort_active) {
      set_sort_order(cat_panel, top_sort_order++);
    }
    if (search_filter_active) {
      block_apply_search_filter(block, search_filter);
    }
    block_end(C, block, true);

    if (open || search_filter_active) {
      int child_sort_order = 0;
      for (PanelType *pt : cat_panels) {
        Panel *child_panel = ui::panel_find_by_type(&cat_panel->children, pt);
        if (child_panel == nullptr) {
          for (Panel &p : cat_panel->children) {
            if (STREQ(p.panelname, pt->idname)) {
              p.type = pt;
              child_panel = &p;
              break;
            }
          }
        }
        char saved_label[BKE_ST_MAXNAME];
        STRNCPY_UTF8(saved_label, pt->label);
        const std::string eff = effective_label(pt);
        const bool swapped_label = (eff != saved_label);
        if (swapped_label) {
          STRNCPY_UTF8(pt->label, eff.c_str());
        }
        ed_panel_draw(C,
                      region,
                      &cat_panel->children,
                      pt,
                      child_panel,
                      width,
                      em,
                      nullptr,
                      search_filter,
                      wm::OpCallContext::InvokeRegionWin,
                      v3d_area,
                      v3d_win);
        if (swapped_label) {
          STRNCPY_UTF8(pt->label, saved_label);
        }
        if (sort_active) {
          set_sort_order(ui::panel_find_by_type(&cat_panel->children, pt), child_sort_order++);
        }
      }
    }

    ui::panel_end(cat_panel, width, 0);
  }

  int x, y;
  ui::panels_end(C, region, &x, &y, sort_changed);

  if (v2d->cur.ymax < -FLT_EPSILON) {
    if (v2d->tot.ymin < -v2d->winy) {
      y = min_ii(y, 0);
    }
    else {
      y = min_ii(y, v2d->cur.ymin);
    }
  }
  y = -y;

  ui::blocklist_update_view_for_buttons(C, &region->runtime->uiblocks);
  if (update_tot_size) {
    ui::view2d_totRect_set(v2d, x, y);
  }
  ui::panels_do_after_block_layout_fns(C, region);
}

void ED_region_draw_overflow_indication(const ScrArea *area,
                                        const ARegion *region,
                                        const rcti *mask)
{
  if (!(region->flag & RGN_FLAG_INDICATE_OVERFLOW)) {
    return;
  }

  const bool is_overlap = ED_region_is_overlap(area->spacetype, region->regiontype);
  const bool is_header = ELEM(region->regiontype, RGN_TYPE_HEADER, RGN_TYPE_TOOL_HEADER);
  const bool narrow = region->v2d.scroll & (V2D_SCROLL_VERTICAL | V2D_SCROLL_HORIZONTAL);
  const float gradient_width = (narrow ? 4.0f : 16.0f) * UI_SCALE_FAC;
  const float transition = 20.0f * UI_SCALE_FAC;

  float opaque[4];
  if (narrow) {
    ui::theme::get_color_3fv(TH_BLACK, opaque);
    opaque[3] = 0.2f;
  }
  else {
    ui::theme::get_color_3fv(TH_BACK, opaque);
    opaque[3] = 1.0f;
    if (!is_header) {
      mul_v3_fl(opaque, 0.85f);
    }
  }

  if (!mask) {
    mask = &region->v2d.mask;
  }

  int width = BLI_rcti_size_x(mask) + 1;
  int height = BLI_rcti_size_y(mask) + 1;
  float offset_x = mask->xmin;
  float offset_y = mask->ymin;

  if (is_overlap) {
    if (is_header) {
      offset_y += 3.0f * UI_SCALE_FAC;
    }
    else if (region->panels.first_) {
      offset_x = UI_PANEL_MARGIN_X;
      width -= (2 * UI_PANEL_MARGIN_X);
    }
  }
  if (BKE_region_panel_categories_search_filter_visible(region)) {
    const float aspect = BLI_rctf_size_y(&region->v2d.cur) /
                         (BLI_rcti_size_y(&region->v2d.mask) + 1);
    height -= UI_PANEL_SEARCH_BLOCK_MARGIN_HEIGHT / aspect;
  }

  rctf rect{};
  float transparent[4];
  copy_v3_v3(transparent, opaque);
  transparent[3] = 0.0f;
  float grad_color[4];

  if (region->v2d.cur.xmax < region->v2d.tot.xmax &&
      !(area->spacetype == SPACE_OUTLINER && region->regiontype == RGN_TYPE_WINDOW))
  {
    /* Right Edge. */
    rect.xmax = offset_x + width;
    rect.xmin = offset_x + rect.xmax - gradient_width;
    rect.ymin = offset_y;
    rect.ymax = height;
    copy_v4_v4(grad_color, opaque);
    grad_color[3] *= std::min((region->v2d.tot.xmax - region->v2d.cur.xmax) / transition, 1.0f);
    ui::draw_roundbox_4fv_ex(&rect, grad_color, transparent, 0.0f, nullptr, 0.0f, 0.0f);
  }
  if (region->v2d.cur.xmin > region->v2d.tot.xmin) {
    /* Left Edge. */
    const bool show_corner_handle = is_header && (U.uiflag & USER_AREA_CORNER_HANDLE) &&
                                    (U.window_management_mode != USER_WM_UNITY);
    rect.xmin = offset_x;
    if (show_corner_handle) {
      rect.xmin += 12.0f * UI_SCALE_FAC;
    }
    rect.xmax = rect.xmin + gradient_width;
    rect.ymin = offset_y;
    rect.ymax = height;
    copy_v4_v4(grad_color, opaque);
    grad_color[3] *= std::min((region->v2d.cur.xmin - region->v2d.tot.xmin) / transition, 1.0f);
    ui::draw_roundbox_4fv_ex(&rect, transparent, grad_color, 0.0f, nullptr, 0.0f, 0.0f);
    if (show_corner_handle) {
      rect.xmin = 0.0f;
      rect.xmax = 12.0f * UI_SCALE_FAC;
      ui::draw_roundbox_4fv_ex(&rect, grad_color, nullptr, 0.0f, nullptr, 0.0f, 0.0f);
    }
  }
  if (region->v2d.cur.ymax < region->v2d.tot.ymax) {
    /* Top Edge. */
    rect.xmin = offset_x;
    rect.xmax = offset_x + width;
    rect.ymax = offset_y + height;
    rect.ymin = rect.ymax - gradient_width;
    copy_v4_v4(grad_color, opaque);
    grad_color[3] *= std::min((region->v2d.tot.ymax - region->v2d.cur.ymax) / transition, 1.0f);
    ui::draw_roundbox_4fv_ex(&rect, grad_color, transparent, 1.0f, nullptr, 0.0f, 0.0f);
  }
  if (region->v2d.cur.ymin > region->v2d.tot.ymin) {
    /* Bottom Edge. */
    rect.xmin = offset_x;
    rect.xmax = offset_x + width;
    rect.ymin = offset_y;
    rect.ymax = rect.ymin + gradient_width;
    copy_v4_v4(grad_color, opaque);
    grad_color[3] *= std::min((region->v2d.cur.ymin - region->v2d.tot.ymin) / transition, 1.0f);
    ui::draw_roundbox_4fv_ex(&rect, transparent, grad_color, 1.0f, nullptr, 0.0f, 0.0f);
  }
}

void ED_region_panels_layout(const bContext *C, ARegion *region)
{
  ED_region_panels_layout_ex(C,
                             region,
                             &region->runtime->type->paneltypes,
                             wm::OpCallContext::InvokeRegionWin,
                             nullptr,
                             nullptr);
}

static void side_panel_draw_search_block(const bContext *C, ARegion *region)
{
  if (!BKE_region_panel_categories_search_filter_visible(region)) {
    return;
  }
  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  if (region->overlap) {
    float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    immUniformColor4fv(color);
  }
  else {
    immUniformThemeColor(TH_BACK);
  }

  immRectf(pos,
           region->v2d.cur.xmin,
           region->v2d.cur.ymax - UI_PANEL_SEARCH_BLOCK_MARGIN_HEIGHT,
           region->v2d.cur.xmax,
           region->v2d.cur.ymax);
  immUnbindProgram();

  const float categories_width = ui::panel_category_tabs_is_visible(region) ?
                                     UI_PANEL_CATEGORY_MARGIN_WIDTH :
                                     0.0f;
  const uiStyle *style = ui::style_get_dpi();

  ui::Block *block = block_begin(C, region, "panel_category_search_block", ui::EmbossType::Emboss);
  const int em = (region->runtime->type->prefsizex) ? 10 : 20;
  const int w = round_fl_to_int(BLI_rctf_size_x(&region->v2d.cur) - categories_width -
                                2.0f * float(style->panelspace));
  ui::block_layout(block,
                   ui::LayoutDirection::Vertical,
                   ui::LayoutType::Panel,
                   style->panelspace,
                   0,
                   w,
                   em,
                   0,
                   style);

  PointerRNA ptr = RNA_pointer_create_discrete(
      id_cast<ID *>(CTX_wm_screen(C)), RNA_Region, region);
  ui::Button *button = ui::uiDefIconButR_prop(block,
                                              ui::ButtonType::Text,
                                              ICON_VIEWZOOM,
                                              0,
                                              0,
                                              std::max<int>(w, 0),
                                              UI_UNIT_Y,
                                              &ptr,
                                              RNA_struct_find_property(&ptr, "search_filter"),
                                              -1,
                                              0,
                                              0,
                                              "");
  ui::button_flag_enable(button, ui::BUT_TEXTEDIT_UPDATE);
  ui::button_extra_operator_icon_add(
      button, "UI_OT_region_clear_filter", wm::OpCallContext::InvokeDefault, ICON_PANEL_CLOSE);

  ui::block_layout_resolve(block);

  /* Make sure the events are consumed from the search and don't reach other UI blocks since this
   * is drawn on top of panels. */
  block_flag_enable(block, ui::BLOCK_CLIP_EVENTS);
  block_bounds_set_normal(block, 0);
  block_end(C, block);
  block_translate(block, 0, region->v2d.cur.ymax - region->v2d.tot.ymax);
  block_draw(C, block);
}

void ED_region_panels_draw(const bContext *C, ARegion *region)
{
  View2D *v2d = &region->v2d;
  const float aspect = BLI_rctf_size_y(&region->v2d.cur) /
                       (BLI_rcti_size_y(&region->v2d.mask) + 1);

  if (region->alignment != RGN_ALIGN_FLOAT) {
    ED_region_clear(C,
                    region,
                    (region->runtime->type->regionid == RGN_TYPE_PREVIEW) ? TH_PREVIEW_BACK :
                                                                            TH_BACK);
  }

  /* reset line width for drawing tabs */
  GPU_line_width(1.0f);

  /* set the view */
  ui::view2d_view_ortho(v2d);

  /* View2D matrix might have changed due to dynamic sized regions. */
  ui::blocklist_update_window_matrix(C, &region->runtime->uiblocks);

  /* draw panels if they are large enough. */
  const bool has_category_tabs = ui::panel_category_tabs_is_visible(region);
  const short min_draw_size = has_category_tabs ?
                                  short(UI_PANEL_CATEGORY_MIN_WIDTH + ui::PANEL_MIN_DRAW_WIDTH) :
                                  std::min(region->runtime->type->prefsizex,
                                           ui::PANEL_MIN_DRAW_WIDTH);
  if (region->winx >= (min_draw_size * UI_SCALE_FAC / aspect)) {
    ui::panels_draw(C, region);
  }
  /* Draw region search on top of panels. */
  side_panel_draw_search_block(C, region);
  /* restore view matrix */
  ui::view2d_view_restore(C);

  /* Set in layout. */
  if (has_category_tabs && region->runtime->category) {
    ui::panel_category_tabs_draw_all(C, region, region->runtime->category);
  }

  /* scrollers */
  bool use_mask = false;
  rcti mask;
  const short alignment = RGN_ALIGN_ENUM_FROM_MASK(region->alignment);
  if (region->runtime->category && ELEM(alignment, RGN_ALIGN_RIGHT, RGN_ALIGN_LEFT) &&
      has_category_tabs)
  {
    use_mask = true;
    ui::view2d_mask_from_win(v2d, &mask);
    const int category_width = round_fl_to_int(ui::view2d_scale_get_x(&region->v2d) *
                                               UI_PANEL_CATEGORY_MARGIN_WIDTH);
    if (alignment == RGN_ALIGN_RIGHT) {
      mask.xmax -= category_width;
    }
    else if (alignment == RGN_ALIGN_LEFT) {
      mask.xmin += category_width;
    }
  }

  ED_region_draw_overflow_indication(CTX_wm_area(C), region, use_mask ? &mask : nullptr);

  /* Hide scrollbars below a threshold. */
  int min_width = has_category_tabs ? 60.0f * UI_SCALE_FAC / aspect :
                                      40.0f * UI_SCALE_FAC / aspect;
  if (BLI_rcti_size_x(&region->winrct) <= min_width) {
    v2d->scroll &= ~(V2D_SCROLL_HORIZONTAL | V2D_SCROLL_VERTICAL);
  }

  ui::view2d_scrollers_draw(v2d, use_mask ? &mask : nullptr);
}

void ED_region_panels_ex(const bContext *C,
                         ARegion *region,
                         wm::OpCallContext op_context,
                         const char *contexts[])
{
  /* TODO: remove? */
  ED_region_panels_layout_ex(
      C, region, &region->runtime->type->paneltypes, op_context, contexts, nullptr);
  ED_region_panels_draw(C, region);
}

void ED_region_panels(const bContext *C, ARegion *region)
{
  /* TODO: remove? */
  ED_region_panels_layout(C, region);
  ED_region_panels_draw(C, region);
}

void ED_region_panels_init(wmWindowManager *wm, ARegion *region)
{
  view2d_region_reinit(&region->v2d, ui::V2D_COMMONVIEW_PANELS_UI, region->winx, region->winy);

  /* Place scroll bars to the left if left-aligned, right if right-aligned. */
  if (region->alignment & RGN_ALIGN_LEFT) {
    region->v2d.scroll &= ~V2D_SCROLL_RIGHT;
    region->v2d.scroll |= V2D_SCROLL_LEFT;
  }
  else if (region->alignment & RGN_ALIGN_RIGHT) {
    region->v2d.scroll &= ~V2D_SCROLL_LEFT;
    region->v2d.scroll |= V2D_SCROLL_RIGHT;
  }

  wmKeyMap *keymap = WM_keymap_ensure(
      wm->runtime->defaultconf, "View2D Buttons List", SPACE_EMPTY, RGN_TYPE_WINDOW);
  WM_event_add_keymap_handler(&region->runtime->handlers, keymap);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Panel Property Search
 * \{ */

/**
 * Check whether any of the buttons generated by the \a panel_type's
 * layout callbacks match the \a search_filter.
 *
 * \param panel: If non-null, use this instead of adding a new panel for the \a panel_type.
 */
static bool panel_property_search(const bContext *C,
                                  ARegion *region,
                                  const uiStyle *style,
                                  Panel *panel,
                                  PanelType *panel_type,
                                  const char *search_filter)
{
  ui::Block *block = block_begin(C, region, panel_type->idname, ui::EmbossType::Emboss);
  block_set_search_only(block, true);

  /* Skip panels that give meaningless search results. */
  if (panel_type->flag & PANEL_TYPE_NO_SEARCH) {
    return false;
  }

  if (panel == nullptr) {
    bool open; /* Dummy variable. */
    panel = panel_begin(region, &region->panels, block, panel_type, panel, &open);
  }

  /* Build the layouts. Because they are only used for search,
   * they don't need any of the proper style or layout information. */
  if (panel->type->draw_header_preset != nullptr) {
    panel->layout = &ui::block_layout(
        block, ui::LayoutDirection::Horizontal, ui::LayoutType::Header, 0, 0, 0, 0, 0, style);
    panel_type->draw_header_preset(C, panel);
  }
  if (panel->type->draw_header != nullptr) {
    panel->layout = &ui::block_layout(
        block, ui::LayoutDirection::Horizontal, ui::LayoutType::Header, 0, 0, 0, 0, 0, style);
    panel_type->draw_header(C, panel);
  }
  if (panel->type->draw != nullptr) [[likely]] {
    panel->layout = &ui::block_layout(
        block, ui::LayoutDirection::Vertical, ui::LayoutType::Panel, 0, 0, 0, 0, 0, style);
    panel_type->draw(C, panel);
  }

  ui::block_layout_free(block);

  /* We could check after each layout to increase the likelihood of returning early,
   * but that probably wouldn't make much of a difference anyway. */
  if (block_apply_search_filter(block, search_filter)) {
    return true;
  }

  for (LinkData &link : panel_type->children) {
    PanelType *panel_type_child = static_cast<PanelType *>(link.data);
    if (!panel_type_child->poll || panel_type_child->poll(C, panel_type_child)) {
      /* Search for the existing child panel here because it might be an instanced
       * child panel with a custom data field that will be needed to build the layout. */
      Panel *child_panel = ui::panel_find_by_type(&panel->children, panel_type_child);
      if (panel_property_search(C, region, style, child_panel, panel_type_child, search_filter)) {
        return true;
      }
    }
  }

  return false;
}

static bool side_region_search_for_context(const bContext *C, ARegion *region, StringRef category)
{
  std::array<const char *, 4> contexts = {nullptr};
  if (CTX_wm_space_image(C)) {
    contexts = ED_image_buttons_contexts(C);
  }
  else if (CTX_wm_view3d(C)) {
    contexts = ED_view3d_buttons_contexts(C);
  }
  return ED_region_property_search(
      C, region, &region->runtime->type->paneltypes, contexts.data(), category.data());
}

static void side_region_search_all_categories(const bContext *C, ARegion *region_original)
{
  /* Avoid searching properties when region is almost collapsed. */
  if (ui::region_panels_fits_only_categories(region_original)) {
    return;
  }
  /* Use local copies of the area and duplicate the region as a mainly-paranoid protection
   * against changing any of the space / region data while running the search. */
  ScrArea *area_original = CTX_wm_area(C);
  ScrArea area_copy = dna::shallow_copy(*area_original);
  ARegion *region_copy = BKE_area_region_copy(area_copy.type, region_original);
  BLI_duplicatelist(&region_copy->panels_category_active,
                    &region_original->panels_category_active);
  /* Set the region visible field. Otherwise some layout code thinks we're drawing in a popup.
   * This likely isn't necessary, but it's nice to emulate a "real" region where possible. */
  region_copy->runtime->visible = true;

  region_copy->runtime->search_filter = region_original->runtime->search_filter;

  CTX_wm_area_set(const_cast<bContext *>(C), &area_copy);
  CTX_wm_region_set(const_cast<bContext *>(C), region_copy);
  region_original->runtime->categories_search_match.clear();

  WorkSpace *workspace = CTX_wm_workspace(C);
  LinkNode *panel_types_stack = nullptr;
  for (PanelType &pt : region_original->runtime->type->paneltypes.items_reversed()) {
    if (panel_add_check(C, workspace, nullptr, nullptr, &pt)) {
      BLI_linklist_prepend_alloca(&panel_types_stack, &pt);
    }
  }
  bool use_categories = true;
  StringRef category = region_panels_collect_categories(
      region_original, panel_types_stack, &use_categories);

  for (PanelCategoryDyn &pc_dyn : region_original->runtime->panels_category) {
    /* Handle search for the current tab in the normal layout pass. */
    /* Actually do the search and store the result in the bitmap. */
    if (category == pc_dyn.idname) {
      continue;
    }
    const bool found = side_region_search_for_context(C, region_copy, pc_dyn.idname);
    if (found) {
      region_original->runtime->categories_search_match.add(pc_dyn.idname);
    }
    ui::blocklist_free(C, region_copy);
  }
  BKE_area_region_free(area_copy.type, region_copy);
  MEM_delete(region_copy);
  CTX_wm_area_set(const_cast<bContext *>(C), area_original);
  CTX_wm_region_set(const_cast<bContext *>(C), region_original);
}

void side_region_property_search(const bContext *C, ARegion *region)
{
  if (!(BKE_region_panel_categories_search_filter_visible(region) &&
        region->flag & RGN_FLAG_SEARCH_FILTER_ACTIVE))
  {
    return;
  }
  side_region_search_all_categories(C, region);
}

bool ED_region_property_search(const bContext *C,
                               ARegion *region,
                               ListBaseT<PanelType> *paneltypes,
                               const char *contexts[],
                               const char *category_override)
{
  ScrArea *area = CTX_wm_area(C);
  WorkSpace *workspace = CTX_wm_workspace(C);
  const uiStyle *style = ui::style_get_dpi();
  const char *search_filter = ED_area_region_search_filter_get(area, region);

  LinkNode *panel_types_stack = nullptr;
  for (PanelType &pt : paneltypes->items_reversed()) {
    if (panel_add_check(C, workspace, contexts, category_override, &pt)) {
      BLI_linklist_prepend_alloca(&panel_types_stack, &pt);
    }
  }

  const char *category = category_override;
  bool use_categories = (category != nullptr) &&
                        BKE_regiontype_uses_categories(region->runtime->type);
  if (use_categories) {
    category = region_panels_collect_categories(region, panel_types_stack, &use_categories);
  }

  /* Run property search for each panel, stopping if a result is found. */
  bool has_result = true;
  bool has_instanced_panel = false;
  for (LinkNode *pt_link = panel_types_stack; pt_link; pt_link = pt_link->next) {
    PanelType *panel_type = static_cast<PanelType *>(pt_link->link);
    /* Note that these checks are duplicated from #ED_region_panels_layout_ex. */
    if (panel_type->flag & PANEL_TYPE_INSTANCED) {
      has_instanced_panel = true;
      continue;
    }

    if (use_categories) {
      if (panel_type->category[0] && !STREQ(category, panel_type->category)) {
        continue;
      }
    }

    /* We start property search with an empty panel list, so there's
     * no point in trying to find an existing panel with this type. */
    has_result = panel_property_search(C, region, style, nullptr, panel_type, search_filter);
    if (has_result) {
      break;
    }
  }

  /* Run property search for instanced panels (created in the layout calls of previous panels). */
  if (!has_result && has_instanced_panel) {
    for (Panel &panel : region->panels) {
      /* Note that these checks are duplicated from #ED_region_panels_layout_ex. */
      if (panel.type == nullptr || !(panel.type->flag & PANEL_TYPE_INSTANCED)) {
        continue;
      }
      if (use_categories) {
        if (panel.type->category[0] && !STREQ(category, panel.type->category)) {
          continue;
        }
      }

      has_result = panel_property_search(C, region, style, &panel, panel.type, search_filter);
      if (has_result) {
        break;
      }
    }
  }

  /* Free the panels and blocks, as they are only used for search. */
  ui::blocklist_free(C, region);
  ui::panels_free_instanced(C, region);
  BKE_area_region_panels_free(&region->panels);

  return has_result;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Headers
 * \{ */

void ED_region_header_layout(const bContext *C, ARegion *region)
{
  const uiStyle *style = ui::style_get_dpi();
  bool region_layout_based = region->flag & RGN_FLAG_DYNAMIC_SIZE;
  const ScrArea *area = CTX_wm_area(C);
  const bool is_global = area && ELEM(area->spacetype, SPACE_TOPBAR, SPACE_STATUSBAR);
  const int offset = is_global ? 4.0f * UI_SCALE_FAC : int(UI_HEADER_OFFSET);

  /* Height of buttons and scaling needed to achieve it. */
  const int buttony = min_ii(UI_UNIT_Y, region->winy - 2 * UI_SCALE_FAC);
  const float buttony_scale = buttony / float(UI_UNIT_Y);

  /* Vertically center buttons. */
  int2 co = {offset, buttony + (region->winy - buttony) / 2};
  int maxco = co.x;

  /* set view2d view matrix for scrolling (without scrollers) */
  ui::view2d_view_ortho(&region->v2d);

  /* draw all headers types */
  for (HeaderType &ht : region->runtime->type->headertypes) {
    if (ht.poll && !ht.poll(C, &ht)) {
      continue;
    }

    ui::Block *block = block_begin(C, region, ht.idname, ui::EmbossType::Emboss);
    ui::Layout &layout = ui::block_layout(block,
                                          ui::LayoutDirection::Horizontal,
                                          ui::LayoutType::Header,
                                          co.x,
                                          co.y,
                                          buttony,
                                          1,
                                          0,
                                          style);

    if (buttony_scale != 1.0f) {
      layout.scale_y_set(buttony_scale);
    }

    Header header = {nullptr};
    if (ht.draw) {
      header.type = &ht;
      header.layout = &layout;
      ht.draw(C, &header);
      if (ht.next) {
        layout.separator();
      }

      /* for view2d */
      co.x = layout.width();
      maxco = std::max(co.x, maxco);
    }

    co = ui::block_layout_resolve(block);

    /* for view2d */
    maxco = std::max(co.x, maxco);

    int new_sizex = (maxco + offset) / UI_SCALE_FAC;

    if (region_layout_based && (region->sizex != new_sizex)) {
      /* region size is layout based and needs to be updated */
      ScrArea *area = CTX_wm_area(C);

      region->sizex = new_sizex;
      ED_area_tag_region_size_update(area, region);
    }

    block_end(C, block);

    /* In most cases there is only ever one header, it never makes sense to draw more than one
     * header in the same region, this results in overlapping buttons, see: #60195. */
    break;
  }

  if (!region_layout_based) {
    maxco += offset;
  }

  /* Always as last. */
  ui::view2d_totRect_set(&region->v2d, maxco, region->winy);

  /* Restore view matrix. */
  ui::view2d_view_restore(C);
}

static void region_draw_blocks_in_view2d(const bContext *C, const ARegion *region)
{
  ui::view2d_view_ortho(&region->v2d);

  /* View2D matrix might have changed due to dynamic sized regions. */
  ui::blocklist_update_window_matrix(C, &region->runtime->uiblocks);

  /* draw blocks */
  ui::blocklist_draw(C, &region->runtime->uiblocks);

  /* restore view matrix */
  ui::view2d_view_restore(C);
}

void ED_region_header_draw(const bContext *C, ARegion *region)
{
  /* clear */
  ED_region_clear(C, region, region_background_color_id(C, region));

  if (GPU_type_matches_ex(GPU_DEVICE_ATI, GPU_OS_UNIX, GPU_DRIVER_OPENSOURCE, GPU_BACKEND_OPENGL))
  {
    /* WORKAROUND: Driver bug. Fixes invalid glyph being rendered (see #147168). */
    BLF_batch_discard();
  }

  region_draw_blocks_in_view2d(C, region);
  ED_region_draw_overflow_indication(CTX_wm_area(C), region);
}

void ED_region_header_draw_with_button_sections(const bContext *C,
                                                const ARegion *region,
                                                const ui::ButtonSectionsAlign align)
{
  const ThemeColorID bgcolorid = region_background_color_id(C, region);

  /* Clear and draw button sections background when using region overlap. Otherwise clear using the
   * background color like normal. */
  if (region->overlap) {
    region_clear_fully_transparent(C);
    ui::region_button_sections_draw(region, bgcolorid, align);
  }
  else {
    ED_region_clear(C, region, bgcolorid);
  }
  region_draw_blocks_in_view2d(C, region);
}

void ED_region_header(const bContext *C, ARegion *region)
{
  /* TODO: remove? */
  ED_region_header_layout(C, region);
  ED_region_header_draw(C, region);
}

void ED_region_header_with_button_sections(const bContext *C,
                                           ARegion *region,
                                           const ui::ButtonSectionsAlign align)
{
  ED_region_header_layout(C, region);
  ED_region_header_draw_with_button_sections(C, region, align);
}

void ED_region_header_init(ARegion *region)
{
  view2d_region_reinit(&region->v2d, ui::V2D_COMMONVIEW_HEADER, region->winx, region->winy);
  region->flag |= RGN_FLAG_INDICATE_OVERFLOW;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Area & Region Sizes
 * \{ */

int ED_area_headersize()
{
  /* Accommodate widget and padding. */
  return U.widget_unit + int(UI_SCALE_FAC * HEADER_PADDING_Y);
}

int ED_area_footersize()
{
  return ED_area_headersize();
}

int ED_area_global_size_y(const ScrArea *area)
{
  BLI_assert(ED_area_is_global(area));
  return round_fl_to_int(area->global->cur_fixed_height * UI_SCALE_FAC);
}
int ED_area_global_min_size_y(const ScrArea *area)
{
  BLI_assert(ED_area_is_global(area));
  return round_fl_to_int(area->global->size_min * UI_SCALE_FAC);
}
int ED_area_global_max_size_y(const ScrArea *area)
{
  BLI_assert(ED_area_is_global(area));
  return round_fl_to_int(area->global->size_max * UI_SCALE_FAC);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Area & Region Queries
 * \{ */

bool ED_area_is_global(const ScrArea *area)
{
  return area->global != nullptr;
}

ScrArea *ED_area_find_under_cursor(const bContext *C, int spacetype, const int event_xy[2])
{
  bScreen *screen = CTX_wm_screen(C);
  wmWindow *win = CTX_wm_window(C);

  ScrArea *area = nullptr;

  if (win->parent) {
    /* If active window is a child, check itself first. */
    area = BKE_screen_find_area_xy(screen, spacetype, event_xy);
  }

  if (!area) {
    /* Check all windows except the active one. */
    int event_xy_other[2];
    wmWindow *win_other = WM_window_find_under_cursor(win, event_xy, event_xy_other);
    if (win_other && win_other != win) {
      win = win_other;
      screen = WM_window_get_active_screen(win);
      area = BKE_screen_find_area_xy(screen, spacetype, event_xy_other);
    }
  }

  if (!area && !win->parent) {
    /* If active window is a parent window, check itself last. */
    area = BKE_screen_find_area_xy(screen, spacetype, event_xy);
  }

  return area;
}

ScrArea *ED_screen_areas_iter_first(const wmWindow *win, const bScreen *screen)
{
  ScrArea *global_area = win->global_areas.areabase.first();

  if (!global_area) {
    return screen->areabase.first();
  }
  if ((global_area->global->flag & GLOBAL_AREA_IS_HIDDEN) == 0) {
    return global_area;
  }
  /* Find next visible area. */
  return ED_screen_areas_iter_next(screen, global_area);
}
ScrArea *ED_screen_areas_iter_next(const bScreen *screen, const ScrArea *area)
{
  if (area->global == nullptr) {
    return area->next;
  }

  for (ScrArea *area_iter = area->next; area_iter; area_iter = area_iter->next) {
    if ((area_iter->global->flag & GLOBAL_AREA_IS_HIDDEN) == 0) {
      return area_iter;
    }
  }
  /* No visible next global area found, start iterating over layout areas. */
  return screen->areabase.first();
}

int ED_region_global_size_y()
{
  return ED_area_headersize(); /* same size as header */
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Info & Metadata Drawing
 * \{ */

void ED_region_info_draw_multiline(ARegion *region,
                                   const char *text_array[],
                                   const float fill_color[4],
                                   const bool full_redraw)
{
  const int header_height = UI_UNIT_Y;
  const uiStyle *style = ui::style_get_dpi();
  int fontid = style->widget.uifont_id;
  int scissor[4];
  int num_lines = 0;

  /* background box */
  rcti rect = *ED_region_visible_rect(region);

  /* Needed in case scripts leave the font size at an unexpected value, see: #102213. */
  BLF_size(fontid, style->widget.points * UI_SCALE_FAC);

  /* Box fill entire width or just around text. */
  if (!full_redraw) {
    const char **text = &text_array[0];
    while (*text) {
      rect.xmax = min_ii(rect.xmax,
                         rect.xmin + BLF_width(fontid, *text, BLF_DRAW_STR_DUMMY_MAX) +
                             1.2f * U.widget_unit);
      text++;
      num_lines++;
    }
  }
  /* Just count the line number. */
  else {
    const char **text = &text_array[0];
    while (*text) {
      text++;
      num_lines++;
    }
  }

  rect.ymin = rect.ymax - header_height * num_lines;

  /* setup scissor */
  GPU_scissor_get(scissor);
  GPU_scissor(rect.xmin, rect.ymin, BLI_rcti_size_x(&rect) + 1, BLI_rcti_size_y(&rect) + 1);

  GPU_blend(GPU_BLEND_ALPHA);
  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4fv(fill_color);
  immRectf(pos, rect.xmin, rect.ymin, rect.xmax + 1, rect.ymax + 1);
  immUnbindProgram();
  GPU_blend(GPU_BLEND_NONE);

  /* text */
  ui::theme::font_theme_color_set(fontid, TH_TEXT_HI);
  BLF_clipping(fontid, rect.xmin, rect.ymin, rect.xmax, rect.ymax);
  BLF_enable(fontid, BLF_CLIPPING);
  int offset = num_lines - 1;
  {
    const char **text = &text_array[0];
    while (*text) {
      BLF_position(fontid,
                   rect.xmin + 0.6f * U.widget_unit,
                   rect.ymin + 0.3f * U.widget_unit + offset * header_height,
                   0.0f);
      BLF_draw(fontid, *text, BLF_DRAW_STR_DUMMY_MAX);
      text++;
      offset--;
    }
  }

  BLF_disable(fontid, BLF_CLIPPING);

  /* restore scissor as it was before */
  GPU_scissor(scissor[0], scissor[1], scissor[2], scissor[3]);
}

void ED_region_info_draw(ARegion *region,
                         const char *text,
                         const float fill_color[4],
                         const bool full_redraw)
{
  const char *text_array[2] = {text, nullptr};
  ED_region_info_draw_multiline(region, text_array, fill_color, full_redraw);
}

struct MetadataPanelDrawContext {
  ui::Layout *layout;
};

static void metadata_panel_draw_field(const char *field, const char *value, void *ctx_v)
{
  MetadataPanelDrawContext *ctx = static_cast<MetadataPanelDrawContext *>(ctx_v);
  ui::Layout &row = ctx->layout->row(false);
  row.label(field, ICON_NONE);
  row.label(value, ICON_NONE);
}

void ED_region_image_metadata_panel_draw(ImBuf *ibuf, ui::Layout *layout)
{
  MetadataPanelDrawContext ctx;
  ctx.layout = layout;
  IMB_metadata_foreach(ibuf, metadata_panel_draw_field, &ctx);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Grid Drawing
 * \{ */

void ED_region_grid_draw(ARegion *region, float zoomx, float zoomy, float x0, float y0)
{
  /* the image is located inside (x0, y0), (x0+1, y0+1) as set by view2d */
  int x1, y1, x2, y2;
  ui::view2d_view_to_region(&region->v2d, x0, y0, &x1, &y1);
  ui::view2d_view_to_region(&region->v2d, x0 + 1.0f, y0 + 1.0f, &x2, &y2);

  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);

  float gridcolor[4];
  ui::theme::get_color_4fv(TH_GRID, gridcolor);

  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  /* To fake alpha-blending, color shading is reduced when alpha is nearing 0. */
  immUniformThemeColorBlendShade(TH_BACK, TH_GRID, gridcolor[3], 20 * gridcolor[3]);
  immRectf(pos, x1, y1, x2, y2);
  immUnbindProgram();

  /* gridsize adapted to zoom level */
  float gridsize = 0.5f * (zoomx + zoomy);
  float gridstep = 1.0f / 32.0f;
  if (gridsize <= 0.0f) {
    return;
  }

  if (gridsize < 1.0f) {
    while (gridsize < 1.0f) {
      gridsize *= 4.0f;
      gridstep *= 4.0f;
    }
  }
  else {
    while (gridsize >= 4.0f) {
      gridsize /= 4.0f;
      gridstep /= 4.0f;
    }
  }

  float blendfac = 0.25f * gridsize - floorf(0.25f * gridsize);
  CLAMP(blendfac, 0.0f, 1.0f);

  int count_fine = 1.0f / gridstep;
  int count_large = 1.0f / (4.0f * gridstep);

  if (count_fine > 0) {
    GPU_vertformat_clear(format);
    pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    uint color = GPU_vertformat_attr_add(format, "color", gpu::VertAttrType::SFLOAT_32_32_32);

    immBindBuiltinProgram(GPU_SHADER_3D_FLAT_COLOR);
    immBegin(GPU_PRIM_LINES, 4 * count_fine + 4 * count_large);

    float theme_color[3];
    ui::theme::get_color_shade_3fv(TH_GRID, int(20.0f * (1.0f - blendfac)), theme_color);
    float fac = 0.0f;

    /* the fine resolution level */
    for (int i = 0; i < count_fine; i++) {
      immAttr3fv(color, theme_color);
      immVertex2f(pos, x1, y1 * (1.0f - fac) + y2 * fac);
      immAttr3fv(color, theme_color);
      immVertex2f(pos, x2, y1 * (1.0f - fac) + y2 * fac);
      immAttr3fv(color, theme_color);
      immVertex2f(pos, x1 * (1.0f - fac) + x2 * fac, y1);
      immAttr3fv(color, theme_color);
      immVertex2f(pos, x1 * (1.0f - fac) + x2 * fac, y2);
      fac += gridstep;
    }

    if (count_large > 0) {
      ui::theme::get_color_3fv(TH_GRID, theme_color);
      fac = 0.0f;

      /* the large resolution level */
      for (int i = 0; i < count_large; i++) {
        immAttr3fv(color, theme_color);
        immVertex2f(pos, x1, y1 * (1.0f - fac) + y2 * fac);
        immAttr3fv(color, theme_color);
        immVertex2f(pos, x2, y1 * (1.0f - fac) + y2 * fac);
        immAttr3fv(color, theme_color);
        immVertex2f(pos, x1 * (1.0f - fac) + x2 * fac, y1);
        immAttr3fv(color, theme_color);
        immVertex2f(pos, x1 * (1.0f - fac) + x2 * fac, y2);
        fac += 4.0f * gridstep;
      }
    }

    immEnd();
    immUnbindProgram();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Visible Rectangle
 * \{ */

/* If the area has overlapping regions, it returns visible rect for Region *region */
/* rect gets returned in local region coordinates */
static void region_visible_rect_calc(ARegion *region, rcti *rect)
{
  ARegion *region_iter = region;

  /* allow function to be called without area */
  while (region_iter->prev) {
    region_iter = region_iter->prev;
  }

  *rect = region->winrct;

  /* check if a region overlaps with the current one */
  for (; region_iter; region_iter = region_iter->next) {
    if (region != region_iter && region_iter->overlap) {
      /* Use the region's animated rect so the visible area tracks its slide/fade animation instead
       * of jumping to the final size at the start or end of the animation. */
      rcti sibling_rect;
      ED_region_blend_rect(region_iter, &sibling_rect);

      if (BLI_rcti_isect(rect, &sibling_rect, nullptr)) {
        int alignment = RGN_ALIGN_ENUM_FROM_MASK(region_iter->alignment);

        if (ELEM(alignment, RGN_ALIGN_LEFT, RGN_ALIGN_RIGHT)) {
          /* Overlap left, also check 1 pixel offset (2 regions on one side). */
          if (abs(rect->xmin - sibling_rect.xmin) < 2) {
            rect->xmin = sibling_rect.xmax;
          }

          /* Overlap right. */
          if (abs(rect->xmax - sibling_rect.xmax) < 2) {
            rect->xmax = sibling_rect.xmin;
          }
        }
        else if (ELEM(alignment, RGN_ALIGN_TOP, RGN_ALIGN_BOTTOM)) {
          /* Same logic as above for vertical regions. */
          if (abs(rect->ymin - sibling_rect.ymin) < 2) {
            rect->ymin = sibling_rect.ymax;
          }
          if (abs(rect->ymax - sibling_rect.ymax) < 2) {
            rect->ymax = sibling_rect.ymin;
          }
        }
        else if (alignment == RGN_ALIGN_FLOAT) {
          /* Skip floating. */
        }
        else {
          BLI_assert_msg(0, "Region overlap with unknown alignment");
        }
      }
    }
  }
  BLI_rcti_translate(rect, -region->winrct.xmin, -region->winrct.ymin);
}

const rcti *ED_region_visible_rect(ARegion *region)
{
  rcti *rect = &region->runtime->visible_rect;
  if (rect->xmin == 0 && rect->ymin == 0 && rect->xmax == 0 && rect->ymax == 0) {
    region_visible_rect_calc(region, rect);
  }
  return rect;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Cache Drawing
 * \{ */

void ED_region_cache_draw_background(ARegion *region)
{
  /* Local coordinate visible rect inside region, to accommodate overlapping ui. */
  const rcti *rect_visible = ED_region_visible_rect(region);
  const int region_bottom = rect_visible->ymin;

  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4ub(128, 128, 255, 64);
  immRectf(pos, 0, region_bottom, region->winx, region_bottom + 8 * UI_SCALE_FAC);
  immUnbindProgram();
}

void ED_region_cache_draw_curfra_label(const int framenr, const float x, const float y)
{
  const uiStyle *style = ui::style_get();
  int fontid = style->widget.uifont_id;

  /* Format frame number. */
  char numstr[32];
  BLF_size(fontid, 11.0f * UI_SCALE_FAC);
  SNPRINTF_UTF8(numstr, "%d", framenr);

  float2 text_dims = {0.0f, 0.0f};
  BLF_width_and_height(fontid, numstr, sizeof(numstr), &text_dims.x, &text_dims.y);
  float padding = 3.0f * UI_SCALE_FAC;

  /* Rounded corner background box. */
  float4 bg_color;
  ui::theme::get_color_shade_4fv(TH_CFRAME, -5, bg_color);
  float4 outline_color;
  ui::theme::get_color_shade_4fv(TH_CFRAME, 5, outline_color);

  rctf rect{};
  rect.xmin = x - text_dims.x / 2 - padding;
  rect.xmax = x + text_dims.x / 2 + padding;
  rect.ymin = y;
  rect.ymax = y + text_dims.y + padding * 2;
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(
      &rect, bg_color, nullptr, 1.0f, outline_color, U.pixelsize, 3 * UI_SCALE_FAC);

  /* Text label. */
  ui::theme::font_theme_color_set(fontid, TH_TEXT_HI);
  BLF_position(fontid, x - text_dims.x * 0.5f, y + padding, 0.0f);
  BLF_draw(fontid, numstr, sizeof(numstr));
}

void ED_region_cache_draw_cached_segments(
    ARegion *region, const int num_segments, const int *points, const int sfra, const int efra)
{
  if (num_segments) {
    /* Local coordinate visible rect inside region, to accommodate overlapping ui. */
    const rcti *rect_visible = ED_region_visible_rect(region);
    const int region_bottom = rect_visible->ymin;

    uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    immUniformColor4ub(128, 128, 255, 128);

    for (int a = 0; a < num_segments; a++) {
      float x1 = float(points[a * 2] - sfra) / (efra - sfra + 1) * region->winx;
      float x2 = float(points[a * 2 + 1] - sfra + 1) / (efra - sfra + 1) * region->winx;

      immRectf(pos, x1, region_bottom, x2, region_bottom + 8 * UI_SCALE_FAC);
      /* TODO(merwin): use primitive restart to draw multiple rects more efficiently */
    }

    immUnbindProgram();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Message Bus Subscription
 * \{ */

void ED_region_message_subscribe(wmRegionMessageSubscribeParams *params)
{
  ARegion *region = params->region;
  const bContext *C = params->context;
  wmMsgBus *mbus = params->message_bus;

  if (region->runtime->gizmo_map != nullptr) {
    WM_gizmomap_message_subscribe(C, region->runtime->gizmo_map, region, mbus);
  }

  if (!region->runtime->uiblocks.is_empty()) {
    ui::region_message_subscribe(region, mbus);
  }

  if (region->runtime->type->message_subscribe != nullptr) {
    region->runtime->type->message_subscribe(params);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Region Snap Size
 * \{ */

int ED_region_snap_size_test(const ARegion *region)
{
  /* Use a larger value because toggling scrollbars can jump in size. */
  const int snap_match_threshold = 16;
  if (region->runtime->type->snap_size != nullptr) {
    const int snap_size_x = region->runtime->type->snap_size(region, region->sizex, 0);
    const int snap_size_y = region->runtime->type->snap_size(region, region->sizey, 1);
    return (((abs(region->sizex - snap_size_x) <= snap_match_threshold) << 0) |
            ((abs(region->sizey - snap_size_y) <= snap_match_threshold) << 1));
  }
  return 0;
}

bool ED_region_snap_size_apply(ARegion *region, int snap_flag)
{
  bool changed = false;
  if (region->runtime->type->snap_size != nullptr) {
    if (snap_flag & (1 << 0)) {
      short snap_size = region->runtime->type->snap_size(region, region->sizex, 0);
      if (snap_size != region->sizex) {
        region->sizex = snap_size;
        changed = true;
      }
    }
    if (snap_flag & (1 << 1)) {
      short snap_size = region->runtime->type->snap_size(region, region->sizey, 1);
      if (snap_size != region->sizey) {
        region->sizey = snap_size;
        changed = true;
      }
    }
  }
  return changed;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Unity-Style Tabbed Window Management
 * \{ */

bool ED_area_has_unity_tabbar(const bScreen *screen, const ScrArea *area)
{
  if (U.window_management_mode != USER_WM_UNITY) {
    return false;
  }
  if (area == nullptr || ED_area_is_global(area)) {
    return false;
  }
  if (area->flag &
      (AREA_FLAG_OFFSCREEN | AREA_FLAG_BORDERLESS_FULLSCREEN | AREA_FLAG_STACKED_FULLSCREEN))
  {
    return false;
  }
  if (screen != nullptr && (screen->temp || screen->state == SCREENFULL)) {
    return false;
  }
  if (const SpaceLink *sl = area->spacedata.first()) {
    if (sl->link_flag & SPACE_FLAG_TYPE_TEMPORARY) {
      return false;
    }
  }
  return true;
}

int ED_area_unity_tabbar_size()
{
  return std::max(18, round_fl_to_int(24.0f * UI_SCALE_FAC));
}

void ED_area_unity_tabs_ensure(ScrArea *area)
{
  if (area == nullptr || ED_area_is_global(area)) {
    return;
  }
  SpaceLink *first = area->spacedata.first();
  if (first == nullptr) {
    return;
  }

  if (!(first->link_flag & SPACE_FLAG_TYPE_TEMPORARY) &&
      !(first->link_flag & SPACE_FLAG_TAB_OPEN))
  {
    /* Ensure the active editor is always a visible open tab. */
    uint8_t max_order = 0;
    bool any_open = false;
    for (SpaceLink &sl : area->spacedata) {
      if ((sl.link_flag & SPACE_FLAG_TAB_OPEN) && !(sl.link_flag & SPACE_FLAG_TYPE_TEMPORARY)) {
        any_open = true;
        max_order = std::max<uint8_t>(max_order, ED_spacelink_unity_tab_order_get(&sl));
      }
    }
    first->link_flag |= SPACE_FLAG_TAB_OPEN;
    ED_spacelink_unity_tab_order_set(first, any_open ? uint8_t(std::min<int>(254, max_order + 1)) :
                                                       0);
  }

  Vector<SpaceLink *, 8> tabs;
  for (SpaceLink &sl : area->spacedata) {
    if ((sl.link_flag & SPACE_FLAG_TAB_OPEN) && !(sl.link_flag & SPACE_FLAG_TYPE_TEMPORARY)) {
      tabs.append(&sl);
    }
  }
  std::stable_sort(tabs.begin(), tabs.end(), [](const SpaceLink *a, const SpaceLink *b) {
    return ED_spacelink_unity_tab_order_get(a) < ED_spacelink_unity_tab_order_get(b);
  });
  for (const int i : tabs.index_range()) {
    ED_spacelink_unity_tab_order_set(tabs[i], uint8_t(std::min<int>(254, i)));
  }
}

static void area_unity_tabs_ensure_and_collect(ScrArea *area, Vector<SpaceLink *, 8> &r_tabs)
{
  r_tabs.clear();
  if (area == nullptr) {
    return;
  }
  ED_area_unity_tabs_ensure(area);
  for (SpaceLink &sl : area->spacedata) {
    if ((sl.link_flag & SPACE_FLAG_TAB_OPEN) && !(sl.link_flag & SPACE_FLAG_TYPE_TEMPORARY)) {
      r_tabs.append(&sl);
    }
  }
  if (r_tabs.size() > 1) {
    bool sorted = true;
    for (int i = 1; i < r_tabs.size(); i++) {
      if (ED_spacelink_unity_tab_order_get(r_tabs[i - 1]) >
          ED_spacelink_unity_tab_order_get(r_tabs[i]))
      {
        sorted = false;
        break;
      }
    }
    if (!sorted) {
      std::stable_sort(r_tabs.begin(), r_tabs.end(), [](const SpaceLink *a, const SpaceLink *b) {
        return ED_spacelink_unity_tab_order_get(a) < ED_spacelink_unity_tab_order_get(b);
      });
    }
  }
  if (r_tabs.is_empty() && area->spacedata.first() != nullptr) {
    r_tabs.append(area->spacedata.first());
  }
}

Vector<SpaceLink *, 8> ED_area_unity_tabs_get(ScrArea *area)
{
  Vector<SpaceLink *, 8> tabs;
  area_unity_tabs_ensure_and_collect(area, tabs);
  return tabs;
}

int ED_area_unity_tabs_count(ScrArea *area)
{
  return int(ED_area_unity_tabs_get(area).size());
}

void ED_area_unity_tab_title_and_icon(const ScrArea *area,
                                      const SpaceLink *sl,
                                      char r_title[64],
                                      int *r_icon)
{
  constexpr size_t title_maxncpy = 64;
  r_title[0] = '\0';
  *r_icon = ICON_VIEW3D;
  if (sl == nullptr) {
    BLI_strncpy_utf8(r_title, "Empty", title_maxncpy);
    return;
  }

  const uint8_t preset = ED_spacelink_unity_tab_preset_get(sl);
  if (preset == UNITY_TAB_PRESET_SCENE && sl->spacetype == SPACE_VIEW3D) {
    BLI_strncpy_utf8(r_title, IFACE_("Scene"), title_maxncpy);
    *r_icon = ICON_VIEW3D;
    return;
  }
  if (preset == UNITY_TAB_PRESET_GAME && sl->spacetype == SPACE_VIEW3D) {
    BLI_strncpy_utf8(r_title, IFACE_("Game"), title_maxncpy);
    *r_icon = ICON_VIEW_CAMERA;
    return;
  }
  if (preset == UNITY_TAB_PRESET_HIERARCHY && sl->spacetype == SPACE_OUTLINER) {
    BLI_strncpy_utf8(r_title, IFACE_("Hierarchy"), title_maxncpy);
    *r_icon = ICON_OUTLINER;
    return;
  }
  if (preset == UNITY_TAB_PRESET_PROJECT && sl->spacetype == SPACE_FILE) {
    BLI_strncpy_utf8(r_title, IFACE_("Project"), title_maxncpy);
    *r_icon = ICON_ASSET_MANAGER;
    return;
  }
  if (preset == UNITY_TAB_PRESET_INSPECTOR && sl->spacetype == SPACE_PROPERTIES) {
    BLI_strncpy_utf8(r_title, IFACE_("Inspector"), title_maxncpy);
    *r_icon = ICON_PROPERTIES;
    return;
  }
  if (preset == UNITY_TAB_PRESET_CONSOLE && sl->spacetype == SPACE_CONSOLE) {
    BLI_strncpy_utf8(r_title, IFACE_("Console"), title_maxncpy);
    *r_icon = ICON_CONSOLE;
    return;
  }

  /* Friendly Unity names for default primary editors while preserving Blender subtype labels. */
  if (sl->spacetype == SPACE_VIEW3D) {
    BLI_strncpy_utf8(r_title, IFACE_("Scene"), title_maxncpy);
    *r_icon = ICON_VIEW3D;
    return;
  }
  if (sl->spacetype == SPACE_OUTLINER) {
    const SpaceOutliner *soops = reinterpret_cast<const SpaceOutliner *>(sl);
    if (ELEM(soops->outlinevis, SO_VIEW_LAYER, SO_SCENES)) {
      BLI_strncpy_utf8(r_title, IFACE_("Hierarchy"), title_maxncpy);
      *r_icon = ICON_OUTLINER;
      return;
    }
  }
  if (sl->spacetype == SPACE_PROPERTIES) {
    BLI_strncpy_utf8(r_title, IFACE_("Inspector"), title_maxncpy);
    *r_icon = ICON_PROPERTIES;
    return;
  }
  if (sl->spacetype == SPACE_FILE) {
    const SpaceFile *sfile = reinterpret_cast<const SpaceFile *>(sl);
    if (sfile->browse_mode == FILE_BROWSE_MODE_ASSETS) {
      BLI_strncpy_utf8(r_title, IFACE_("Project"), title_maxncpy);
      *r_icon = ICON_ASSET_MANAGER;
      return;
    }
  }

  /* Evaluate SpaceType::space_name_get / space_icon_get against this specific SpaceLink. */
  ScrArea dummy{};
  if (area) {
    dummy.totrct = area->totrct;
    dummy.winx = area->winx;
    dummy.winy = area->winy;
  }
  dummy.spacetype = sl->spacetype;
  dummy.type = BKE_spacetype_from_id(sl->spacetype);
  dummy.spacedata.first_ = const_cast<SpaceLink *>(sl);
  dummy.spacedata.last_ = const_cast<SpaceLink *>(sl);

  const StringRefNull name = ED_area_name(&dummy);
  BLI_strncpy_utf8(r_title, IFACE_(name.c_str()), title_maxncpy);
  *r_icon = ED_area_icon(&dummy);
}

bool ED_area_unity_tab_can_close(const bContext *C,
                                 const wmWindow *win,
                                 const bScreen *screen,
                                 ScrArea *area)
{
  if (area == nullptr || ED_area_is_global(area)) {
    return false;
  }
  if (ED_area_unity_tabs_count(area) > 1) {
    return true;
  }
  if (screen != nullptr && screen->state == SCREENNORMAL) {
    for (ScrArea &neighbor : screen->areabase) {
      if (&neighbor != area && neighbor.global == nullptr &&
          area_getorientation(&neighbor, area) != SCREEN_DIR_NONE)
      {
        return true;
      }
    }
  }
  /* Secondary floating OS window with a single area can close the window itself. */
  if (win != nullptr && win->global_areas.areabase.is_empty()) {
    const wmWindowManager *wm = C ? CTX_wm_manager(C) : (G_MAIN ? G_MAIN->wm.first() : nullptr);
    if (wm != nullptr && !BLI_listbase_is_single(&wm->windows)) {
      return true;
    }
  }
  return false;
}

void ED_area_unity_tabbar_layout_calc(const bContext *C,
                                      const wmWindow *win,
                                      const bScreen *screen,
                                      ScrArea *area,
                                      UnityTabBarLayout *r_layout)
{
  *r_layout = UnityTabBarLayout{};
  if (area == nullptr) {
    return;
  }

  const float scale = UI_SCALE_FAC;
  const int tabbar_h = ED_area_unity_tabbar_size();

  r_layout->bar_rect.xmin = area->totrct.xmin;
  r_layout->bar_rect.xmax = area->totrct.xmax;
  r_layout->bar_rect.ymax = area->totrct.ymax;
  r_layout->bar_rect.ymin = std::max(area->totrct.ymin, area->totrct.ymax - tabbar_h + 1);

  const int btn_w = std::max(14, round_fl_to_int(21.0f * scale));
  const int pad_x = std::max(2, round_fl_to_int(3.0f * scale));
  const int pad_y = std::max(1, round_fl_to_int(2.0f * scale));

  const int menu_xmax = std::max(r_layout->bar_rect.xmin, r_layout->bar_rect.xmax - pad_x);
  const int menu_xmin = std::max(r_layout->bar_rect.xmin, menu_xmax - btn_w);
  BLI_rcti_init(&r_layout->menu_rect,
                menu_xmin,
                menu_xmax,
                r_layout->bar_rect.ymin + pad_y,
                std::max(r_layout->bar_rect.ymin + pad_y, r_layout->bar_rect.ymax - pad_y));

  const int add_xmax = std::max(r_layout->bar_rect.xmin, menu_xmin - 1);
  const int add_xmin = std::max(r_layout->bar_rect.xmin, add_xmax - btn_w);
  BLI_rcti_init(&r_layout->add_rect,
                add_xmin,
                add_xmax,
                r_layout->bar_rect.ymin + pad_y,
                std::max(r_layout->bar_rect.ymin + pad_y, r_layout->bar_rect.ymax - pad_y));

  Vector<SpaceLink *, 8> open_tabs = ED_area_unity_tabs_get(area);
  if (open_tabs.is_empty()) {
    return;
  }

  const bool can_close_any = ED_area_unity_tab_can_close(C, win, screen, area);
  uiFontStyle tab_fstyle = *UI_FSTYLE_WIDGET;
  tab_fstyle.points = std::max(8.0f, tab_fstyle.points * 0.94f);
  tab_fstyle.bold = 0;
  tab_fstyle.italic = 0;
  tab_fstyle.shadow = 0;
  ui::fontstyle_set(&tab_fstyle);
  const int font_id = tab_fstyle.uifont_id;
  BLF_disable(font_id, BLF_BOLD | BLF_ITALIC | BLF_SHADOW);

  const int tabs_xmin = std::min(add_xmin, r_layout->bar_rect.xmin + pad_x);
  const int tabs_xmax = std::max(tabs_xmin, add_xmin - pad_x);
  const int avail_w = std::max(0, tabs_xmax - tabs_xmin);
  const int gap = std::max(1, round_fl_to_int(1.0f * scale));
  const int total_gaps = std::max(0, int(open_tabs.size()) - 1) * gap;
  const int usable_w = std::max(0, avail_w - total_gaps);

  const int min_ideal_w = round_fl_to_int(76.0f * scale);
  const int max_ideal_w = round_fl_to_int(220.0f * scale);
  const int icon_extra = round_fl_to_int(58.0f * scale);

  Vector<int, 8> ideal_widths(open_tabs.size());
  int sum_ideal = 0;

  r_layout->tabs.resize(open_tabs.size());
  for (const int i : open_tabs.index_range()) {
    UnityTabItemLayout &item = r_layout->tabs[i];
    item.sl = open_tabs[i];
    item.tab_index = i;
    item.is_active = (item.sl == area->spacedata.first());
    ED_area_unity_tab_title_and_icon(area, item.sl, item.title, &item.icon);

    const int text_w = round_fl_to_int(BLF_width(font_id, item.title, strlen(item.title)));
    ideal_widths[i] = std::clamp(text_w + icon_extra, min_ideal_w, max_ideal_w);
    sum_ideal += ideal_widths[i];
  }

  const float shrink = (sum_ideal > usable_w && sum_ideal > 0) ?
                           (float(usable_w) / float(sum_ideal)) :
                           1.0f;

  int cur_x = tabs_xmin;
  const int close_sz = std::max(11, round_fl_to_int(14.0f * scale));
  const int close_min_tab_w = round_fl_to_int(52.0f * scale);

  for (const int i : open_tabs.index_range()) {
    UnityTabItemLayout &item = r_layout->tabs[i];
    int tab_w = std::max(round_fl_to_int(24.0f * scale), round_fl_to_int(ideal_widths[i] * shrink));
    if (cur_x + tab_w > tabs_xmax) {
      tab_w = std::max(0, tabs_xmax - cur_x);
    }
    const int top_inset = item.is_active ? std::max(1, round_fl_to_int(1.0f * scale)) :
                                           std::max(2, round_fl_to_int(2.0f * scale));
    BLI_rcti_init(&item.tab_rect,
                  cur_x,
                  cur_x + tab_w,
                  r_layout->bar_rect.ymin,
                  std::max(r_layout->bar_rect.ymin, r_layout->bar_rect.ymax - top_inset));

    item.show_close = can_close_any && (tab_w >= close_min_tab_w);
    if (item.show_close) {
      const int cx_max = item.tab_rect.xmax - std::max(3, round_fl_to_int(4.0f * scale));
      const int cx_min = std::max(item.tab_rect.xmin, cx_max - close_sz);
      const int cy_mid = BLI_rcti_cent_y(&item.tab_rect);
      BLI_rcti_init(&item.close_rect,
                    cx_min,
                    cx_max,
                    cy_mid - close_sz / 2,
                    cy_mid - close_sz / 2 + close_sz);
    }
    cur_x += tab_w + gap;
  }
}

bool ED_area_unity_tab_activate(bContext *C, wmWindow *win, ScrArea *area, SpaceLink *sl_target)
{
  if (C == nullptr || win == nullptr || area == nullptr || sl_target == nullptr) {
    return false;
  }
  if (BLI_findindex(&area->spacedata, sl_target) == -1) {
    return false;
  }
  SpaceLink *slold = area->spacedata.first();
  if (slold == sl_target) {
    sl_target->link_flag |= SPACE_FLAG_TAB_OPEN;
    return true;
  }

  wmWindow *prev_win = CTX_wm_window(C);
  ScrArea *prev_area = CTX_wm_area(C);
  ARegion *prev_region = CTX_wm_region(C);

  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, nullptr);

  ED_area_exit(C, area);

#ifdef WITH_INPUT_IME
  if (win->runtime && win->runtime->ghostwin) {
    WM_window_IME_end(win);
  }
#endif

  if (slold) {
    slold->regionbase = area->regionbase;
  }
  area->regionbase = sl_target->regionbase;
  sl_target->regionbase.clear_no_delete();
  sl_target->link_flag &= ~SPACE_FLAG_TYPE_WAS_ACTIVE;
  sl_target->link_flag |= SPACE_FLAG_TAB_OPEN;

  BLI_remlink(&area->spacedata, sl_target);
  BLI_addhead(&area->spacedata, sl_target);

  area->spacetype = sl_target->spacetype;
  area->type = BKE_spacetype_from_id(area->spacetype);
  area->butspacetype = SPACE_EMPTY;
  area->butspacetype_subtype = 0;
  area->runtime.tool = nullptr;
  area->runtime.is_tool_set = false;

  ED_area_unity_tabs_ensure(area);

  if (bScreen *screen = WM_window_get_active_screen(win)) {
    screen->active_region = nullptr;
    screen->do_draw = true;
  }

  ED_area_init(C, win, area);
  ED_area_do_refresh(C, area);

  if (area->spacetype == SPACE_VIEW3D) {
    DEG_tag_on_visible_update(CTX_data_main(C), false);
  }

  WM_event_add_mousemove(win);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SPACE | ND_SPACE_CHANGED, area);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SCREEN | NA_EDITED, nullptr);
  ED_area_tag_refresh(area);
  ED_area_tag_redraw(area);

  CTX_wm_window_set(C, prev_win);
  CTX_wm_area_set(C, prev_area);
  CTX_wm_region_set(C, (prev_area == area) ? nullptr : prev_region);
  return true;
}

SpaceLink *ED_area_unity_tab_add(bContext *C,
                                 wmWindow *win,
                                 ScrArea *area,
                                 const eSpace_Type space_type,
                                 const int space_subtype,
                                 const uint8_t tab_preset)
{
  if (C == nullptr || win == nullptr || area == nullptr) {
    return nullptr;
  }
  SpaceType *st = BKE_spacetype_from_id(space_type);
  if (st == nullptr || st->create == nullptr) {
    return nullptr;
  }

  ED_area_unity_tabs_ensure(area);
  const int open_count = ED_area_unity_tabs_count(area);

  wmWindow *prev_win = CTX_wm_window(C);
  ScrArea *prev_area = CTX_wm_area(C);
  ARegion *prev_region = CTX_wm_region(C);

  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, nullptr);

  SpaceLink *slold = area->spacedata.first();
  ED_area_exit(C, area);

#ifdef WITH_INPUT_IME
  if (win->runtime && win->runtime->ghostwin) {
    WM_window_IME_end(win);
  }
#endif

  if (slold) {
    slold->regionbase = area->regionbase;
    area->regionbase.clear_no_delete();
  }

  Scene *scene = WM_window_get_active_scene(win);
  SpaceLink *sl_new = st->create(area, scene);
  sl_new->link_flag |= SPACE_FLAG_TAB_OPEN;
  ED_spacelink_unity_tab_order_set(sl_new, uint8_t(std::min<int>(254, open_count)));
  ED_spacelink_unity_tab_preset_set(sl_new, tab_preset);

  BLI_addhead(&area->spacedata, sl_new);
  area->regionbase = sl_new->regionbase;
  sl_new->regionbase.clear_no_delete();

  area->spacetype = space_type;
  area->type = st;
  area->butspacetype = SPACE_EMPTY;
  area->butspacetype_subtype = 0;
  area->runtime.tool = nullptr;
  area->runtime.is_tool_set = false;

  if (space_type == SPACE_VIEW3D) {
    View3D *v3d = reinterpret_cast<View3D *>(sl_new);
    if (scene) {
      BKE_screen_view3d_sync(v3d, scene);
      if (!v3d->camera && scene->camera) {
        v3d->camera = scene->camera;
      }
    }
    if (tab_preset == UNITY_TAB_PRESET_GAME) {
      v3d->flag2 |= V3D_HIDE_OVERLAYS;
      v3d->flag2 &= ~V3D_LOCK_CAMERA;
      v3d->gizmo_flag |= V3D_GIZMO_HIDE;
      v3d->shading.type = OB_RENDER;
      BKE_unity_game_view_aspect_set(v3d, UNITY_GAME_ASPECT_FREE);
      for (ARegion &region : area->regionbase) {
        if (region.regiontype == RGN_TYPE_HEADER) {
          region.flag &= ~RGN_FLAG_HIDDEN;
          region.alignment = RGN_ALIGN_TOP;
        }
        else if (region.regiontype == RGN_TYPE_WINDOW && region.regiondata != nullptr) {
          RegionView3D *rv3d = static_cast<RegionView3D *>(region.regiondata);
          rv3d->camzoom = BKE_screen_view3d_zoom_from_fac(1.0f);
          rv3d->camdx = 0.0f;
          rv3d->camdy = 0.0f;
          rv3d->camroll = 0.0f;
          rv3d->rflag &= ~RV3D_FLIP_X;
          if (v3d->camera != nullptr) {
            rv3d->persp = RV3D_CAMOB;
          }
        }
        else {
          region.flag |= RGN_FLAG_HIDDEN;
        }
      }
    }
  }

  ED_area_unity_tabs_ensure(area);

  if (bScreen *screen = WM_window_get_active_screen(win)) {
    screen->active_region = nullptr;
    screen->do_draw = true;
  }

  ED_area_init(C, win, area);
  if (space_subtype >= 0 && st->space_subtype_set != nullptr) {
    st->space_subtype_set(area, space_subtype);
  }
  ED_area_do_refresh(C, area);

  if (area->spacetype == SPACE_VIEW3D) {
    DEG_tag_on_visible_update(CTX_data_main(C), false);
  }
  else if (area->spacetype == SPACE_NODE) {
    /* Ensure active node tree context is initialized for newly added Shader/GeoNodes tabs. */
    ED_area_tag_refresh(area);
  }

  WM_event_add_mousemove(win);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SPACE | ND_SPACE_CHANGED, area);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SCREEN | NA_EDITED, nullptr);
  ED_area_tag_refresh(area);
  ED_area_tag_redraw(area);

  CTX_wm_window_set(C, prev_win);
  CTX_wm_area_set(C, prev_area);
  CTX_wm_region_set(C, (prev_area == area) ? nullptr : prev_region);
  return sl_new;
}

static void unity_free_inactive_spacelink(ScrArea *area, SpaceLink *sl)
{
  BLI_assert(sl != area->spacedata.first());
  SpaceType *st = BKE_spacetype_from_id(sl->spacetype);
  for (ARegion &region : sl->regionbase) {
    BKE_area_region_free(st, &region);
  }
  sl->regionbase.free_no_destruct();
  if (st && st->free) {
    st->free(sl);
  }
  BLI_freelinkN(&area->spacedata, sl);
}

bool ED_area_unity_tab_close(bContext *C,
                             wmWindow *win,
                             bScreen *screen,
                             ScrArea *area,
                             SpaceLink *sl_close,
                             bool *r_area_or_win_closed)
{
  if (r_area_or_win_closed) {
    *r_area_or_win_closed = false;
  }
  if (C == nullptr || win == nullptr || screen == nullptr || area == nullptr ||
      sl_close == nullptr)
  {
    return false;
  }
  if (BLI_findindex(&area->spacedata, sl_close) == -1) {
    return false;
  }

  Vector<SpaceLink *, 8> open_tabs = ED_area_unity_tabs_get(area);
  if (open_tabs.size() > 1) {
    const int idx = open_tabs.first_index_of_try(sl_close);
    if (sl_close == area->spacedata.first()) {
      const int next_idx = (idx >= 0 && idx + 1 < int(open_tabs.size())) ? (idx + 1) :
                                                                           std::max(0, idx - 1);
      SpaceLink *next_tab = open_tabs[next_idx];
      if (next_tab == sl_close) {
        next_tab = (open_tabs[0] == sl_close) ? open_tabs[1] : open_tabs[0];
      }
      ED_area_unity_tab_activate(C, win, area, next_tab);
    }

    /* sl_close is now guaranteed inactive. */
    unity_free_inactive_spacelink(area, sl_close);
    ED_area_unity_tabs_ensure(area);
    screen->do_draw = true;
    ED_area_tag_redraw(area);
    WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SCREEN | NA_EDITED, nullptr);
    return true;
  }

  /* Last tab in this area: collapse area into neighbor, or close secondary floating OS window. */
  if (screen->state == SCREENMAXIMIZED && area->full != nullptr) {
    /* Unmaximize first before closing if maximized, or refuse closing sole maximized tab. */
    return false;
  }

  wmWindow *prev_win = CTX_wm_window(C);
  CTX_wm_window_set(C, win);
  const bool area_closed = screen_area_close(C, nullptr, screen, area);
  if (area_closed) {
    screen->skip_handling = true;
    WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SCREEN | NA_EDITED, nullptr);
    if (prev_win == win) {
      CTX_wm_area_set(C, screen->areabase.first());
      CTX_wm_region_set(C, nullptr);
    }
    else {
      CTX_wm_window_set(C, prev_win);
    }
    return true;
  }

  CTX_wm_window_set(C, prev_win);

  /* Check if this is a secondary floating OS window with a single editor. */
  wmWindowManager *wm = CTX_wm_manager(C);
  if (win->global_areas.areabase.is_empty() && screen->areabase.is_single() &&
      !BLI_listbase_is_single(&wm->windows))
  {
    if (r_area_or_win_closed) {
      *r_area_or_win_closed = true;
    }
    wm_window_close_request(C, wm, win);
    if (prev_win == win) {
      CTX_wm_window_set(C, nullptr);
    }
    return true;
  }

  return false;
}

bool ED_area_unity_tab_close_others(bContext *C,
                                    wmWindow *win,
                                    ScrArea *area,
                                    SpaceLink *sl_keep)
{
  if (C == nullptr || win == nullptr || area == nullptr || sl_keep == nullptr) {
    return false;
  }
  if (BLI_findindex(&area->spacedata, sl_keep) == -1) {
    return false;
  }
  if (area->spacedata.first() != sl_keep) {
    ED_area_unity_tab_activate(C, win, area, sl_keep);
  }

  Vector<SpaceLink *, 8> open_tabs = ED_area_unity_tabs_get(area);
  bool changed = false;
  for (SpaceLink *sl : open_tabs) {
    if (sl != sl_keep) {
      unity_free_inactive_spacelink(area, sl);
      changed = true;
    }
  }
  if (changed) {
    ED_area_unity_tabs_ensure(area);
    if (bScreen *screen = WM_window_get_active_screen(win)) {
      screen->do_draw = true;
    }
    ED_area_tag_redraw(area);
    WM_event_add_notifier_ex(CTX_wm_manager(C), win, NC_SCREEN | NA_EDITED, nullptr);
  }
  return changed;
}

static SpaceLink *unity_duplicate_spacelink(ScrArea *area, SpaceLink *sl_src)
{
  if (area == nullptr || sl_src == nullptr) {
    return nullptr;
  }
  SpaceType *st = BKE_spacetype_from_id(sl_src->spacetype);
  if (st == nullptr || st->duplicate == nullptr) {
    return nullptr;
  }
  SpaceLink *sl_copy = st->duplicate(sl_src);
  sl_copy->regionbase.clear_no_delete();

  ListBaseT<ARegion> *src_regions = (sl_src == area->spacedata.first()) ? &area->regionbase :
                                                                          &sl_src->regionbase;
  for (ARegion &reg : *src_regions) {
    ARegion *reg_copy = BKE_area_region_copy(st, &reg);
    BLI_addtail(&sl_copy->regionbase, reg_copy);
  }
  sl_copy->link_flag |= SPACE_FLAG_TAB_OPEN;
  sl_copy->link_flag &= ~(SPACE_FLAG_TYPE_TEMPORARY | SPACE_FLAG_TYPE_WAS_ACTIVE);
  ED_spacelink_unity_tab_preset_set(sl_copy, ED_spacelink_unity_tab_preset_get(sl_src));
  return sl_copy;
}

SpaceLink *ED_area_unity_tab_duplicate(bContext *C,
                                       wmWindow *win,
                                       ScrArea *area,
                                       SpaceLink *sl_src)
{
  if (C == nullptr || win == nullptr || area == nullptr || sl_src == nullptr) {
    return nullptr;
  }
  SpaceLink *sl_copy = unity_duplicate_spacelink(area, sl_src);
  if (sl_copy == nullptr) {
    return nullptr;
  }
  const int insert_order = int(ED_spacelink_unity_tab_order_get(sl_src)) + 1;
  ED_area_unity_tab_attach(C, win, area, sl_copy, insert_order);
  return sl_copy;
}

SpaceLink *ED_area_unity_tab_detach(bContext *C,
                                    wmWindow *win_src,
                                    bScreen *screen_src,
                                    ScrArea *area_src,
                                    SpaceLink *sl_move,
                                    const bool close_empty_area,
                                    bool *r_src_area_closed,
                                    bool *r_close_src_win)
{
  if (r_src_area_closed) {
    *r_src_area_closed = false;
  }
  if (r_close_src_win) {
    *r_close_src_win = false;
  }
  if (C == nullptr || win_src == nullptr || screen_src == nullptr || area_src == nullptr ||
      sl_move == nullptr)
  {
    return nullptr;
  }
  if (BLI_findindex(&area_src->spacedata, sl_move) == -1) {
    return nullptr;
  }

  Vector<SpaceLink *, 8> open_tabs = ED_area_unity_tabs_get(area_src);
  if (open_tabs.size() > 1) {
    if (sl_move == area_src->spacedata.first()) {
      const int idx = open_tabs.first_index_of_try(sl_move);
      const int next_idx = (idx >= 0 && idx + 1 < int(open_tabs.size())) ? (idx + 1) :
                                                                           std::max(0, idx - 1);
      SpaceLink *next_tab = open_tabs[next_idx];
      if (next_tab == sl_move) {
        next_tab = (open_tabs[0] == sl_move) ? open_tabs[1] : open_tabs[0];
      }
      ED_area_unity_tab_activate(C, win_src, area_src, next_tab);
    }
    /* sl_move is now inactive with its regions packed in sl_move->regionbase. */
    BLI_remlink(&area_src->spacedata, sl_move);
    sl_move->next = sl_move->prev = nullptr;
    ED_area_unity_tabs_ensure(area_src);
    screen_src->do_draw = true;
    ED_area_tag_redraw(area_src);
    return sl_move;
  }

  /* Sole tab in area_src: check whether area_src or floating win_src can actually close. */
  const bool can_close_src = ED_area_unity_tab_can_close(C, win_src, screen_src, area_src);
  if (!can_close_src) {
    /* Main window's last remaining panel & tab: return a duplicate so the main window stays
     * valid while allowing tear-off! */
    return unity_duplicate_spacelink(area_src, sl_move);
  }

  wmWindow *prev_win = CTX_wm_window(C);
  ScrArea *prev_area = CTX_wm_area(C);
  ARegion *prev_region = CTX_wm_region(C);

  CTX_wm_window_set(C, win_src);
  CTX_wm_area_set(C, area_src);
  CTX_wm_region_set(C, nullptr);

  ED_area_exit(C, area_src);

#ifdef WITH_INPUT_IME
  if (win_src->runtime && win_src->runtime->ghostwin) {
    WM_window_IME_end(win_src);
  }
#endif

  sl_move->regionbase = area_src->regionbase;
  area_src->regionbase.clear_no_delete();
  BLI_remlink(&area_src->spacedata, sl_move);
  sl_move->next = sl_move->prev = nullptr;

  /* Keep area_src minimally valid before closing it or closing its floating window. */
  if (SpaceLink *cached = area_src->spacedata.first()) {
    area_src->regionbase = cached->regionbase;
    cached->regionbase.clear_no_delete();
    cached->link_flag |= SPACE_FLAG_TAB_OPEN;
    area_src->spacetype = cached->spacetype;
    area_src->type = BKE_spacetype_from_id(area_src->spacetype);
  }
  else {
    screen_area_spacelink_add(WM_window_get_active_scene(win_src), area_src, SPACE_VIEW3D);
    area_src->spacetype = SPACE_VIEW3D;
    area_src->type = BKE_spacetype_from_id(SPACE_VIEW3D);
    if (SpaceLink *dummy_sl = area_src->spacedata.first()) {
      dummy_sl->link_flag |= SPACE_FLAG_TAB_OPEN;
    }
  }
  screen_src->active_region = nullptr;

  if (close_empty_area) {
    if (screen_area_close(C, nullptr, screen_src, area_src)) {
      if (r_src_area_closed) {
        *r_src_area_closed = true;
      }
    }
    else {
      ED_area_init(C, win_src, area_src);
      wmWindowManager *wm = CTX_wm_manager(C);
      if (win_src->global_areas.areabase.is_empty() && screen_src->areabase.is_single() &&
          !BLI_listbase_is_single(&wm->windows))
      {
        if (r_close_src_win) {
          *r_close_src_win = true;
        }
      }
    }
  }
  else {
    ED_area_init(C, win_src, area_src);
  }

  CTX_wm_window_set(C, prev_win);
  CTX_wm_area_set(C, (prev_area == area_src) ? nullptr : prev_area);
  CTX_wm_region_set(C, (prev_area == area_src) ? nullptr : prev_region);
  return sl_move;
}

void ED_area_unity_tab_attach(bContext *C,
                              wmWindow *win_dst,
                              ScrArea *area_dst,
                              SpaceLink *sl_move,
                              const int insert_order)
{
  if (C == nullptr || win_dst == nullptr || area_dst == nullptr || sl_move == nullptr) {
    return;
  }

  ED_area_unity_tabs_ensure(area_dst);
  Vector<SpaceLink *, 8> dst_tabs = ED_area_unity_tabs_get(area_dst);
  const int clamped_order = (insert_order < 0) ?
                                int(dst_tabs.size()) :
                                std::clamp(insert_order, 0, int(dst_tabs.size()));

  for (const int i : dst_tabs.index_range()) {
    const int ord = (i >= clamped_order) ? (i + 1) : i;
    ED_spacelink_unity_tab_order_set(dst_tabs[i], uint8_t(std::min<int>(254, ord)));
  }

  wmWindow *prev_win = CTX_wm_window(C);
  ScrArea *prev_area = CTX_wm_area(C);
  ARegion *prev_region = CTX_wm_region(C);

  CTX_wm_window_set(C, win_dst);
  CTX_wm_area_set(C, area_dst);
  CTX_wm_region_set(C, nullptr);

  SpaceLink *dst_old = area_dst->spacedata.first();
  ED_area_exit(C, area_dst);

#ifdef WITH_INPUT_IME
  if (win_dst->runtime && win_dst->runtime->ghostwin) {
    WM_window_IME_end(win_dst);
  }
#endif

  if (dst_old) {
    dst_old->regionbase = area_dst->regionbase;
    area_dst->regionbase.clear_no_delete();
  }

  sl_move->link_flag |= SPACE_FLAG_TAB_OPEN;
  sl_move->link_flag &= ~(SPACE_FLAG_TYPE_TEMPORARY | SPACE_FLAG_TYPE_WAS_ACTIVE);
  ED_spacelink_unity_tab_order_set(sl_move, uint8_t(std::min<int>(254, clamped_order)));

  BLI_addhead(&area_dst->spacedata, sl_move);
  area_dst->regionbase = sl_move->regionbase;
  sl_move->regionbase.clear_no_delete();

  area_dst->spacetype = sl_move->spacetype;
  area_dst->type = BKE_spacetype_from_id(area_dst->spacetype);
  area_dst->butspacetype = SPACE_EMPTY;
  area_dst->butspacetype_subtype = 0;
  area_dst->runtime.tool = nullptr;
  area_dst->runtime.is_tool_set = false;

  ED_area_unity_tabs_ensure(area_dst);

  if (bScreen *screen_dst = WM_window_get_active_screen(win_dst)) {
    screen_dst->active_region = nullptr;
    screen_dst->do_draw = true;
  }

  ED_area_init(C, win_dst, area_dst);
  ED_area_do_refresh(C, area_dst);

  if (area_dst->spacetype == SPACE_VIEW3D) {
    DEG_tag_on_visible_update(CTX_data_main(C), false);
  }

  WM_event_add_mousemove(win_dst);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win_dst, NC_SPACE | ND_SPACE_CHANGED, area_dst);
  WM_event_add_notifier_ex(CTX_wm_manager(C), win_dst, NC_SCREEN | NA_EDITED, nullptr);
  ED_area_tag_refresh(area_dst);
  ED_area_tag_redraw(area_dst);

  CTX_wm_window_set(C, prev_win);
  CTX_wm_area_set(C, prev_area);
  CTX_wm_region_set(C, (prev_area == area_dst) ? nullptr : prev_region);
}

static void unity_tearoff_area_setup_fn(bScreen * /*screen*/, ScrArea *area_new, void *user_data)
{
  SpaceLink *sl = static_cast<SpaceLink *>(user_data);
  BKE_screen_area_free(area_new);

  sl->link_flag |= SPACE_FLAG_TAB_OPEN;
  sl->link_flag &= ~(SPACE_FLAG_TYPE_TEMPORARY | SPACE_FLAG_TYPE_WAS_ACTIVE);
  ED_spacelink_unity_tab_order_set(sl, 0);

  BLI_addhead(&area_new->spacedata, sl);
  area_new->regionbase = sl->regionbase;
  sl->regionbase.clear_no_delete();
  area_new->spacetype = sl->spacetype;
  area_new->type = BKE_spacetype_from_id(area_new->spacetype);
  ED_area_tag_redraw(area_new);
}

wmWindow *ED_area_unity_tab_tearoff(bContext *C,
                                    wmWindow *win_src,
                                    bScreen *screen_src,
                                    ScrArea *area_src,
                                    SpaceLink *sl_target,
                                    const int2 win_local_pos,
                                    bool *r_close_src_win)
{
  if (r_close_src_win) {
    *r_close_src_win = false;
  }
  if (C == nullptr || win_src == nullptr || screen_src == nullptr || area_src == nullptr ||
      sl_target == nullptr)
  {
    return nullptr;
  }

  const int w = std::max(320, int(area_src->winx));
  const int h = std::max(240, int(area_src->winy));

  bool src_area_closed = false;
  bool close_src_win = false;
  SpaceLink *sl_detached = ED_area_unity_tab_detach(
      C, win_src, screen_src, area_src, sl_target, true, &src_area_closed, &close_src_win);
  if (sl_detached == nullptr) {
    return nullptr;
  }

  const rcti window_rect = {win_src->posx + win_local_pos.x,
                            win_src->posx + win_local_pos.x + w,
                            win_src->posy + win_local_pos.y,
                            win_src->posy + win_local_pos.y + h};

  wmWindow *prev_win = CTX_wm_window(C);
  CTX_wm_window_set(C, win_src);
  wmWindow *newwin = WM_window_open(C,
                                    nullptr,
                                    &window_rect,
                                    SPACE_EMPTY,
                                    false,
                                    false,
                                    false,
                                    WIN_ALIGN_ABSOLUTE,
                                    unity_tearoff_area_setup_fn,
                                    static_cast<void *>(sl_detached));
  CTX_wm_window_set(C, prev_win);

  if (newwin == nullptr) {
    /* Rollback if OS window creation failed: free detached space safely. */
    SpaceType *st = BKE_spacetype_from_id(sl_detached->spacetype);
    for (ARegion &region : sl_detached->regionbase) {
      BKE_area_region_free(st, &region);
    }
    sl_detached->regionbase.free_no_destruct();
    if (st && st->free) {
      st->free(sl_detached);
    }
    MEM_delete(sl_detached);
    return nullptr;
  }

  if (r_close_src_win) {
    *r_close_src_win = close_src_win;
  }
  WM_event_add_notifier(C, NC_SCREEN | NA_EDITED, nullptr);
  return newwin;
}

/** \} */

}  // namespace blender
