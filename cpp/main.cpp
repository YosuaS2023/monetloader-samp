#include "aml_stuff.h"
#include "bass_manager.h"
#include "compat.h"
#include "file_manager.h"
#include "game/CEntity.h"
#include "game/RenderWare.h"
#include "game/ScriptCommands.h"
#include "game/audiostream_sync.h"
#include "game/common.h"
#include "game/customgxt.h"
#include "game/netinfo.h"
#include "game/rakhook.h"
#include "gui/render.h"
#include "gui/touch_handler.h"
#include "hook/monethook.h"
#include "lib_manager.h"
#include "logger.h"
#include "offsets.h"
#include "raknet/RakClientInterface.h"
#include "script/modules/mimgui/renderer.h"
#include "script/script_manager.h"
#include "utils/android.h"
#include <chrono>
#include <dlfcn.h>
#include <jni.h>
#include <spdlog/spdlog.h>
#include <thread>

namespace {
#if SAMP_MODE >= 1
// ------ NetInfo ------
bool g_can_process_netinfo = false;

monethook::hook<bool(void*)> o_crunningscript_process;
bool h_crunningscript_process(void* self)
{
  g_can_process_netinfo = true;
  bool result = o_crunningscript_process(self);
  g_can_process_netinfo = false;
  return result;
}

monethook::hook<void(CEntity*)> o_cworld_add;
void h_cworld_add(CEntity* entity)
{
  o_cworld_add(entity);
  game::netinfo::add(entity); // If entity is added after player or vehicle RPC add, it is them
}

monethook::hook<void(CEntity*)> o_cworld_remove;
void h_cworld_remove(CEntity* entity)
{
  game::netinfo::remove(entity); // If entity is removed after player or vehicle RPC remove, it is them
  o_cworld_remove(entity);
}
#endif

// ------ Touch handling ------
struct touch_info {
  int type;
  int num;
  int x, y;
};
std::mutex g_touch_queue_lock;
std::deque<touch_info> g_touch_queue;

void submit_touch(int type, int num, int x, int y);

monethook::hook<void(int, int, int, int)> o_and_touchevent;
void h_and_touchevent(int type, int num, int x, int y)
{
  if (lua::script_manager::initialized()) {
    submit_touch(type == 4 ? touch_handler::touch_type::POP : type, num, x, y);
  } else {
    o_and_touchevent(type, num, x, y);
  }
}

#if SAMP_MODE >= 1
struct NvVec2 {
  float x, y;

  bool operator==(const NvVec2& rhs) const
  {
    return x == rhs.x && y == rhs.y;
  }
  bool operator!=(const NvVec2& rhs) const
  {
    return !(*this == rhs);
  }
};
struct NvEvent {
  int type; // 4 - multitouch
  int mt_flags; // 0xFF00 - pointers, 0x00FF - action
  NvVec2 posn[4]; // 3rd and 4th fingers don't really belong here, but they belong according to Arizona layout
};
monethook::hook<void(NvEvent*)> o_nveventinsertnewest;
void h_nveventinsertnewest(NvEvent* ev)
{
  static NvVec2 pointers_posns[4];
  if (!ev || ev->type != 4) {
    return o_nveventinsertnewest(ev);
  }

  int action = ev->mt_flags & 0x00FF;
  if (action == 4) { // cancel
    action = touch_handler::touch_type::POP;
  }
  int num = (ev->mt_flags & 0xFF00) >> 8;

  if (action != touch_handler::touch_type::MOVE) {
    submit_touch(action, num, static_cast<int>(ev->posn[num].x), static_cast<int>(ev->posn[num].y));
  }

  for (int i = 0; i < 4; ++i) {
    if (ev->posn[i] != pointers_posns[i]) {
      if (action != touch_handler::touch_type::MOVE && i == num) {
        pointers_posns[i] = ev->posn[i];
        continue;
      }

      submit_touch(touch_handler::touch_type::MOVE, i, static_cast<int>(ev->posn[i].x), static_cast<int>(ev->posn[i].y));
      pointers_posns[i] = ev->posn[i];
    }
  }
}
#endif

bool on_touch(int type, int num, int x, int y)
{
  if (gui::render::handle_touch(type, num, x, y)) {
    return true;
  }
  if (lua::mimgui::handle_touch(type, num, x, y)) {
    return true;
  }

  bool consumed = false;
  lua::script_manager::for_each_event_handler("onTouch",
      [&consumed, type, num, x, y](sol::protected_function fn) -> std::optional<sol::error> {
        auto pfr = fn(type, num, x, y);
        if (!pfr.valid()) {
          sol::error e = pfr;
          return e;
        }

        auto t_bool = pfr.get<std::optional<bool>>();
        if (t_bool.has_value() && *t_bool == false) {
          consumed = true;
        }
        return std::nullopt;
      });

  return consumed;
}

void submit_touch(int type, int num, int x, int y)
{
  std::lock_guard<std::mutex> lock { g_touch_queue_lock };
  g_touch_queue.emplace_back(type, num, x, y);
}

void process_touch()
{
  std::lock_guard<std::mutex> lock { g_touch_queue_lock };

  for (auto& i : g_touch_queue) {
    if (!on_touch(i.type, i.num, i.x, i.y)) {
      using and_touchevent_t = void (*)(int, int, int, int);
      if (o_and_touchevent.applied())
        o_and_touchevent(i.type, i.num, i.x, i.y);
      else
        (*reinterpret_cast<and_touchevent_t*>(lib_manager::got_and_touchevent))(i.type, i.num, i.x, i.y);
    }
  }

  g_touch_queue.clear();
}

// ------ Script Processing ------
bool g_had_run_lua;
bool g_game_restarted;

monethook::hook<void()> o_cgame_process;
void h_cgame_process()
{
  g_had_run_lua = false;
  process_touch();
  game::audiostream_sync::process();
  rakhook::process(); // Safe to call even before RakHook is initialized since it only checks queue which is filled after init
  game::netinfo::process();
  o_cgame_process();
  if (!g_had_run_lua) { // Scripts are not processed in pause
    if (g_game_restarted) {
      lua::script_manager::on_game_restart();
      g_game_restarted = false;
    }

    lua::script_manager::run(game::IsPaused());
  }
}

monethook::hook<void()> o_cthescripts_init;
void h_cthescripts_init()
{
  g_game_restarted = true; // Scripts are being reinitialized
  o_cthescripts_init();
}

monethook::hook<void()> o_cthescripts_process;
void h_cthescripts_process()
{
  static bool once = false;
  logger::log<logger::LV_DEBUG, false>(nullptr, "{}", "Hooks ScriptProcess GTASA.so");
  o_cthescripts_process();
  if (!once) {
#ifdef NEW_INPUT_SYSTEM
    {
      andutils::java_getter java { };
      andutils::jni::input_init(java.env());
    }
#endif

    game::scripting::InitSafeProcessing();
    lua::script_manager::init();
    g_game_restarted = false;
    once = true;
  } else {
    if (g_game_restarted) {
      lua::script_manager::on_game_restart();
      g_game_restarted = false;
    }
    lua::script_manager::run(game::IsPaused());
  }
  g_had_run_lua = true;
}

monethook::hook<void()> o_cgame_shutdown;
void h_cgame_shutdown()
{
  lua::script_manager::shutdown();
  o_cgame_shutdown();
}

// ------ Render ------
bool g_has_to_do_render;

monethook::hook<void()> o_chid_flushqueuedtext;
void h_chid_flushqueuedtext()
{
  o_chid_flushqueuedtext();
  g_has_to_do_render = true; // We need to render in CameraEndUpdate to render after Arizona
}

monethook::hook<rw::RwBool(void*, void*, std::int32_t)> o_opengl_cameraendupdate;
rw::RwBool h_opengl_cameraendupdate(void* out, void* camera_in, std::int32_t in)
{
  if (g_has_to_do_render) {
    lua::script_manager::for_each_event_handler("onD3DPresent", [](sol::protected_function fn) -> std::optional<sol::error> {
      auto pfr = fn();
      if (!pfr.valid()) {
        sol::error e = pfr;
        return e;
      }
      return std::nullopt;
    });

    gui::render::render(); // Render only at end of Idle
    lua::mimgui::render();
    gui::render::render_overlay();
    g_has_to_do_render = false;
  }
  return o_opengl_cameraendupdate(out, camera_in, in);
}

// ------ SA-MP ------
#if SAMP_MODE >= 1
monethook::hook<void*(char*, const char*, int, const char*, const char*)> o_netgame_ctor;
void* h_netgame_ctor(char* self, const char* address, int port, const char* nickname, const char* password)
{
  void* result = o_netgame_ctor(self, address, port, nickname, password);
  rakhook::init(
      *reinterpret_cast<RakClientInterface**>(self + compat::rakclientinterface_netgame_offset),
      lib_manager::samp_receive_ignore);
  game::netinfo::address = address;
  game::netinfo::port = static_cast<std::uint16_t>(port);
  return result;
}
#endif
inline const char* safe_dlerror()
{
  const char* e = dlerror();
  return e ? e : "(no error)";
}

void do_init()
{
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: ENTER");

  void* handle = dlopen(compat::gtasa_name.c_str(), RTLD_LAZY);
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: dlopen('{}') handle={}", compat::gtasa_name, handle);
  if (!handle) {
    logger::log<logger::LV_ERROR, false>(nullptr,
        "do_init: dlopen GTASA GAGAL: {}", safe_dlerror());
    return;
  }

  // ------ Hook addresses ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === Hook addresses ===");

  dlerror();
  auto cgame_process = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN5CGame7ProcessEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cgame_process=0x{:x} (dlerror='{}')", cgame_process, safe_dlerror());

  dlerror();
  auto cthescripts_init = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN11CTheScripts4InitEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cthescripts_init=0x{:x} (dlerror='{}')", cthescripts_init, safe_dlerror());

  dlerror();
  auto cthescripts_process = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN11CTheScripts7ProcessEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cthescripts_process=0x{:x} (dlerror='{}')", cthescripts_process, safe_dlerror());

  dlerror();
  auto cgame_shutdown = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN5CGame8ShutdownEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cgame_shutdown=0x{:x} (dlerror='{}')", cgame_shutdown, safe_dlerror());

  dlerror();
  auto chid_flushqueuedtext = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN4CHID15FlushQueuedTextEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: chid_flushqueuedtext=0x{:x} (dlerror='{}')", chid_flushqueuedtext, safe_dlerror());

  dlerror();
  auto opengl_cameraendupdate = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z24_rwOpenGLCameraEndUpdatePvS_i"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: opengl_cameraendupdate=0x{:x} (dlerror='{}')", opengl_cameraendupdate, safe_dlerror());

#if SAMP_MODE >= 1
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === SAMP-mode hook addresses ===");

  dlerror();
  auto crunningscript_process = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN14CRunningScript7ProcessEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: crunningscript_process=0x{:x} (dlerror='{}')", crunningscript_process, safe_dlerror());

  dlerror();
  auto cworld_add = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN6CWorld3AddEP7CEntity"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cworld_add=0x{:x} (dlerror='{}')", cworld_add, safe_dlerror());

  dlerror();
  auto cworld_remove = reinterpret_cast<uintptr_t>(dlsym(handle, "_ZN6CWorld6RemoveEP7CEntity"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: cworld_remove=0x{:x} (dlerror='{}')", cworld_remove, safe_dlerror());
#endif

  // ------ GOT addresses ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === GOT addresses ===");
  dlerror();
  lib_manager::got_and_touchevent = reinterpret_cast<uintptr_t>(dlsym(handle, "_Z14AND_TouchEventiiii"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: got_and_touchevent=0x{:x} (dlerror='{}')", lib_manager::got_and_touchevent, safe_dlerror());

  // ------ Common addresses ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === Common addresses ===");

  dlerror();
  lib_manager::process_one_command = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN14CRunningScript17ProcessOneCommandEv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: process_one_command=0x{:x} (dlerror='{}')", lib_manager::process_one_command, safe_dlerror());

  dlerror();
  lib_manager::ctouchinterface_istouched = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN15CTouchInterface9IsTouchedENS_9WidgetIDsEP9CVector2Di"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: ctouchinterface_istouched=0x{:x} (dlerror='{}')", lib_manager::ctouchinterface_istouched, safe_dlerror());

  dlerror();
  lib_manager::ascii_to_gxt_char = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14AsciiToGxtCharPKcPt"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: ascii_to_gxt_char=0x{:x} (dlerror='{}')", lib_manager::ascii_to_gxt_char, safe_dlerror());

  dlerror();
  lib_manager::gxt_char_to_ascii = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14GxtCharToAsciiPth"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: gxt_char_to_ascii=0x{:x} (dlerror='{}')", lib_manager::gxt_char_to_ascii, safe_dlerror());

  dlerror();
  lib_manager::add_big_message = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN9CMessages13AddBigMessageEPtjt"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: add_big_message=0x{:x} (dlerror='{}')", lib_manager::add_big_message, safe_dlerror());

  dlerror();
  lib_manager::add_message = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN9CMessages10AddMessageEPKcPtjtb"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: add_message=0x{:x} (dlerror='{}')", lib_manager::add_message, safe_dlerror());

  dlerror();
  lib_manager::add_message_jumpq = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN9CMessages15AddMessageJumpQEPKcPtjtb"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: add_message_jumpq=0x{:x} (dlerror='{}')", lib_manager::add_message_jumpq, safe_dlerror());

  dlerror();
  lib_manager::process_line_of_sight = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CWorld18ProcessLineOfSightERK7CVectorS2_R9CColPointRP7CEntitybbbbbbbb"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: process_line_of_sight=0x{:x} (dlerror='{}')", lib_manager::process_line_of_sight, safe_dlerror());

  dlerror();
  lib_manager::calc_screen_coors = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN7CSprite15CalcScreenCoorsERK5RwV3dPS0_PfS4_bb"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: calc_screen_coors=0x{:x} (dlerror='{}')", lib_manager::calc_screen_coors, safe_dlerror());

  // ------ Render addresses ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === Render addresses ===");

  dlerror();
  lib_manager::set_scissor = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN7CWidget10SetScissorER5CRect"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: set_scissor=0x{:x} (dlerror='{}')", lib_manager::set_scissor, safe_dlerror());

  dlerror();
  lib_manager::rw_render_state_get = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z16RwRenderStateGet13RwRenderStatePv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_render_state_get=0x{:x} (dlerror='{}')", lib_manager::rw_render_state_get, safe_dlerror());

  dlerror();
  lib_manager::rw_render_state_set = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z16RwRenderStateSet13RwRenderStatePv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_render_state_set=0x{:x} (dlerror='{}')", lib_manager::rw_render_state_set, safe_dlerror());

  dlerror();
  lib_manager::rwim2d_render_indexed_primitive = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z35RwIm2DRenderIndexedPrimitive_BUGFIX15RwPrimitiveTypeP14RwOpenGLVertexiPti"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rwim2d_render_indexed_primitive=0x{:x} (dlerror='{}')", lib_manager::rwim2d_render_indexed_primitive, safe_dlerror());

  dlerror();
  lib_manager::rwim2d_get_near_screen_z = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z20RwIm2DGetNearScreenZv"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rwim2d_get_near_screen_z=0x{:x} (dlerror='{}')", lib_manager::rwim2d_get_near_screen_z, safe_dlerror());

  dlerror();
  lib_manager::rw_raster_destroy = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z15RwRasterDestroyP8RwRaster"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_raster_destroy=0x{:x} (dlerror='{}')", lib_manager::rw_raster_destroy, safe_dlerror());

  dlerror();
  lib_manager::rw_raster_create = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14RwRasterCreateiiii"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_raster_create=0x{:x} (dlerror='{}')", lib_manager::rw_raster_create, safe_dlerror());

  dlerror();
  lib_manager::rw_raster_set_from_image = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z20RwRasterSetFromImageP8RwRasterP7RwImage"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_raster_set_from_image=0x{:x} (dlerror='{}')", lib_manager::rw_raster_set_from_image, safe_dlerror());

  dlerror();
  lib_manager::rw_raster_lock = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z12RwRasterLockP8RwRasterhi"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_raster_lock=0x{:x} (dlerror='{}')", lib_manager::rw_raster_lock, safe_dlerror());

  dlerror();
  lib_manager::rw_raster_unlock = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14RwRasterUnlockP8RwRaster"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_raster_unlock=0x{:x} (dlerror='{}')", lib_manager::rw_raster_unlock, safe_dlerror());

  dlerror();
  lib_manager::rw_image_create = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z13RwImageCreateiii"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_image_create=0x{:x} (dlerror='{}')", lib_manager::rw_image_create, safe_dlerror());

  dlerror();
  lib_manager::rw_image_allocate_pixels = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z21RwImageAllocatePixelsP7RwImage"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_image_allocate_pixels=0x{:x} (dlerror='{}')", lib_manager::rw_image_allocate_pixels, safe_dlerror());

  dlerror();
  lib_manager::rw_image_find_raster_format = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z23RwImageFindRasterFormatP7RwImageiPiS1_S1_S1_"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_image_find_raster_format=0x{:x} (dlerror='{}')", lib_manager::rw_image_find_raster_format, safe_dlerror());

  dlerror();
  lib_manager::rw_image_destroy = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14RwImageDestroyP7RwImage"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rw_image_destroy=0x{:x} (dlerror='{}')", lib_manager::rw_image_destroy, safe_dlerror());

  dlerror();
  lib_manager::rt_png_image_read = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_Z14RtPNGImageReadPKc"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rt_png_image_read=0x{:x} (dlerror='{}')", lib_manager::rt_png_image_read, safe_dlerror());

  // ------ Variable addresses ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === Variable addresses ===");

  dlerror();
  lib_manager::ped_pool = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CPools11ms_pPedPoolE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: ped_pool=0x{:x} (dlerror='{}')", lib_manager::ped_pool, safe_dlerror());

  dlerror();
  lib_manager::vehicle_pool = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CPools15ms_pVehiclePoolE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: vehicle_pool=0x{:x} (dlerror='{}')", lib_manager::vehicle_pool, safe_dlerror());

  dlerror();
  lib_manager::object_pool = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CPools14ms_pObjectPoolE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: object_pool=0x{:x} (dlerror='{}')", lib_manager::object_pool, safe_dlerror());

  dlerror();
  lib_manager::radar_traces = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CRadar13ms_RadarTraceE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: radar_traces=0x{:x} (dlerror='{}')", lib_manager::radar_traces, safe_dlerror());

  dlerror();
  lib_manager::mobile_menu = reinterpret_cast<std::uintptr_t>(dlsym(handle, "gMobileMenu"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: mobile_menu=0x{:x} (dlerror='{}')", lib_manager::mobile_menu, safe_dlerror());

  dlerror();
  lib_manager::pause_1 = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CTimer11m_UserPauseE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: pause_1=0x{:x} (dlerror='{}')", lib_manager::pause_1, safe_dlerror());

  dlerror();
  lib_manager::pause_2 = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN6CTimer11m_CodePauseE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: pause_2=0x{:x} (dlerror='{}')", lib_manager::pause_2, safe_dlerror());

  dlerror();
  lib_manager::rsglobal = reinterpret_cast<std::uintptr_t>(dlsym(handle, "RsGlobal"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: rsglobal=0x{:x} (dlerror='{}')", lib_manager::rsglobal, safe_dlerror());

  dlerror();
  lib_manager::thetext = reinterpret_cast<std::uintptr_t>(dlsym(handle, "TheText"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: thetext=0x{:x} (dlerror='{}')", lib_manager::thetext, safe_dlerror());

  dlerror();
  lib_manager::thecamera = reinterpret_cast<std::uintptr_t>(dlsym(handle, "TheCamera"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: thecamera=0x{:x} (dlerror='{}')", lib_manager::thecamera, safe_dlerror());

  dlerror();
  lib_manager::recip_near_clip = reinterpret_cast<std::uintptr_t>(dlsym(handle, "_ZN9CSprite2d13RecipNearClipE"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: recip_near_clip=0x{:x} (dlerror='{}')", lib_manager::recip_near_clip, safe_dlerror());

  dlerror();
  lib_manager::pads = reinterpret_cast<std::uintptr_t>(dlsym(handle, "Pads"));
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: pads=0x{:x} (dlerror='{}')", lib_manager::pads, safe_dlerror());

  // ------ customgxt ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === customgxt::init ===");
  customgxt::init(handle);
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: customgxt::init DONE");

  // dlclose(handle);
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: dlclose GTASA done");

  // ------ Hooking ------
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === Hooking GTASA ===");

  if (cgame_process != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cgame_process (0x{:x})", cgame_process);
    o_cgame_process = { cgame_process, h_cgame_process };
    o_cgame_process.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cgame_process OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cgame_process (NULL)");
  }

  if (cthescripts_init != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cthescripts_init (0x{:x})", cthescripts_init);
    o_cthescripts_init = { cthescripts_init, h_cthescripts_init };
    o_cthescripts_init.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cthescripts_init OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cthescripts_init (NULL)");
  }

  if (cthescripts_process != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cthescripts_process (0x{:x})", cthescripts_process);
    o_cthescripts_process = { cthescripts_process, h_cthescripts_process };
    o_cthescripts_process.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cthescripts_process OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cthescripts_process (NULL)");
  }

  if (cgame_shutdown != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cgame_shutdown (0x{:x})", cgame_shutdown);
    o_cgame_shutdown = { cgame_shutdown, h_cgame_shutdown };
    o_cgame_shutdown.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cgame_shutdown OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cgame_shutdown (NULL)");
  }

  if (chid_flushqueuedtext != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply chid_flushqueuedtext (0x{:x})", chid_flushqueuedtext);
    o_chid_flushqueuedtext = { chid_flushqueuedtext, h_chid_flushqueuedtext };
    o_chid_flushqueuedtext.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: chid_flushqueuedtext OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP chid_flushqueuedtext (NULL)");
  }

  if (opengl_cameraendupdate != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply opengl_cameraendupdate (0x{:x})", opengl_cameraendupdate);
    o_opengl_cameraendupdate = { opengl_cameraendupdate, h_opengl_cameraendupdate };
    o_opengl_cameraendupdate.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: opengl_cameraendupdate OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP opengl_cameraendupdate (NULL)");
  }

#if SAMP_MODE == 0
  if (lib_manager::got_and_touchevent != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: SAMP_MODE==0, apply and_touchevent");
    o_and_touchevent = { lib_manager::got_and_touchevent, h_and_touchevent };
    o_and_touchevent.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: and_touchevent OK");
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP and_touchevent (NULL)");
  }
#endif

#if SAMP_MODE >= 1
  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: === SA-MP init ===");
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: dlopen samp='{}'", compat::samp_name);

  dlerror();
  void* samp_handle = dlopen(compat::samp_name.c_str(), RTLD_LAZY);
  logger::log<logger::LV_DEBUG, false>(nullptr,
      "do_init: samp_handle={} (dlerror='{}')", samp_handle, safe_dlerror());

  if (!samp_handle) {
    logger::log<logger::LV_ERROR, false>(nullptr,
        "do_init: dlopen SAMP GAGAL: {}", safe_dlerror());
  }

  if (samp_handle) {
    lib_manager::samp_base = 1;   // ← marker bahwa libsamp sudah loaded
  }

  uintptr_t scan_netgame = 0;
  uintptr_t scan_raknet = 0;
  if (samp_handle) {
    dlerror();
    scan_netgame = reinterpret_cast<uintptr_t>(dlsym(samp_handle, compat::cnetgame_ctor_pattern));
    logger::log<logger::LV_DEBUG, false>(nullptr,
        "do_init: scan_netgame=0x{:x} symbol='{}' (dlerror='{}')",
        scan_netgame, compat::cnetgame_ctor_pattern, safe_dlerror());

    dlerror();
    scan_raknet = reinterpret_cast<uintptr_t>(dlsym(samp_handle, compat::receiveignorerpc_pattern));
    logger::log<logger::LV_DEBUG, false>(nullptr,
        "do_init: scan_raknet=0x{:x} symbol='{}' (dlerror='{}')",
        scan_raknet, compat::receiveignorerpc_pattern, safe_dlerror());
  }

  if (
#if SAMP_MODE == 1
      lib_manager::samp_base != 0 &&
#endif
      scan_netgame != 0 && scan_raknet != 0) {
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: SA-MP valid, apply hooks");

#ifdef __thumb__
    scan_netgame |= 1;
    scan_raknet |= 1;
#endif

    if (crunningscript_process != 0) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply crunningscript_process");
      o_crunningscript_process = { crunningscript_process, h_crunningscript_process };
      o_crunningscript_process.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: crunningscript_process OK");
    } else {
      logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP crunningscript_process (NULL)");
    }

    if (cworld_add != 0) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cworld_add");
      o_cworld_add = { cworld_add, h_cworld_add };
      o_cworld_add.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cworld_add OK");
    } else {
      logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cworld_add (NULL)");
    }

    if (cworld_remove != 0) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply cworld_remove");
      o_cworld_remove = { cworld_remove, h_cworld_remove };
      o_cworld_remove.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: cworld_remove OK");
    } else {
      logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP cworld_remove (NULL)");
    }

    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply netgame_ctor (0x{:x})", scan_netgame);
    o_netgame_ctor = { scan_netgame, h_netgame_ctor };
    o_netgame_ctor.apply();
    logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: netgame_ctor OK");

    if (compat::use_samp_touch_workaround) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply nveventinsertnewest");
      o_nveventinsertnewest = { lib_manager::gtasa_base + (compat::nveventinsertnewest_offset | 1), h_nveventinsertnewest };
      o_nveventinsertnewest.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: nveventinsertnewest OK");
    } else if (lib_manager::got_and_touchevent != 0) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply and_touchevent (SAMP path)");
      o_and_touchevent = { lib_manager::got_and_touchevent, h_and_touchevent };
      o_and_touchevent.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: and_touchevent OK");
    } else {
      logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP and_touchevent (NULL)");
    }

    lib_manager::samp_receive_ignore = scan_raknet;
    logger::log<logger::LV_DEBUG, false>(nullptr,
        "do_init: samp_receive_ignore set to 0x{:x}", lib_manager::samp_receive_ignore);
  } else {
    logger::log<logger::LV_ERROR, false>(nullptr,
        "do_init: SA-MP TIDAK VALID! scan_netgame=0x{:x} scan_raknet=0x{:x}",
        scan_netgame, scan_raknet);
#if SAMP_MODE == 2
    logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SAMP_MODE==2, exit(0)");
    exit(0);
#elif SAMP_MODE == 1
    lib_manager::samp_base = 0;
    if (lib_manager::got_and_touchevent != 0) {
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: apply and_touchevent (fallback)");
      o_and_touchevent = { lib_manager::got_and_touchevent, h_and_touchevent };
      o_and_touchevent.apply();
      logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: and_touchevent OK");
    } else {
      logger::log<logger::LV_ERROR, false>(nullptr, "do_init: SKIP and_touchevent (NULL)");
    }
#endif
  }
#endif

  logger::log<logger::LV_DEBUG, false>(nullptr, "do_init: EXIT sukses");
}

bool check_libs_loaded()
{
  monethook::library_map::snapshot();

  std::string suffix_gtasa = "/" + compat::gtasa_name;
  // Some random invalid unicode characters
  std::string suffix_samp = compat::samp_name.empty() ? "\xFF\xFF\xFF\xFF" : "/" + compat::samp_name;

  for (auto& i : monethook::library_map::get()) {
    if (i.first.find(suffix_gtasa) != std::string::npos) {
      lib_manager::gtasa_base = i.second.start;
      lib_manager::gtasa_path = i.first;
#if SAMP_MODE >= 1
    } else if (i.first.find(suffix_samp) != std::string::npos) {
      lib_manager::samp_base = i.second.start;
      lib_manager::samp_path = i.first;
    }
#else
      break;
    }
#endif
  }

  if (lib_manager::gtasa_base != 0
#if SAMP_MODE == 2
      && lib_manager::samp_base != 0
#endif
  ) {
    void* handle = dlopen(compat::gtasa_name.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    if (!handle) {
      return false;
    }
    dlclose(handle);

#if SAMP_MODE == 1
    if (lib_manager::samp_base != 0) {
#endif
#if SAMP_MODE >= 1
      handle = dlopen(compat::samp_name.c_str(), RTLD_LAZY | RTLD_NOLOAD);
      if (!handle) {
        return false;
      }
      dlclose(handle);
#endif
#if SAMP_MODE == 1
    }
#endif

    return true;
  }
  return false;
}

bool check_libs_via_dlopen()
{
  // Cek GTASA
  void* gtasa_handle = dlopen(compat::gtasa_name.c_str(), RTLD_LAZY | RTLD_NOLOAD);
  if (!gtasa_handle) {
    return false;
  }
  dlclose(gtasa_handle);

#if SAMP_MODE >= 1
  // Cek SAMP (kalau nama kosong, skip)
  if (!compat::samp_name.empty()) {
    void* samp_handle = dlopen(compat::samp_name.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    if (!samp_handle) {
      return false;
    }
    dlclose(samp_handle);
  }
#endif

  return true;
}

void init_thread()
{
  int count = 0;
  while (!check_libs_via_dlopen()) {
    count++;
    logger::log<logger::LV_DEBUG, false>(nullptr, "count {}", count);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // Safety: kalau 15 detik tidak ketemu, paksa lanjut
    if (count >= 1500) {
      logger::log<logger::LV_ERROR, false>(nullptr,
          "timeout nunggu libs, paksa lanjut do_init()");
      break;
    }
  }
  logger::log<logger::LV_DEBUG, false>(nullptr, "{}", "success check libs loaded");
  do_init();
}

// void init_thread()
// {
//   int count = 0;
//   while (!check_libs_loaded()) {
//     count++;
//     logger::log<logger::LV_DEBUG, false>(nullptr, "count {}", count);
//     std::this_thread::sleep_for(std::chrono::milliseconds(10));
//   }
//   logger::log<logger::LV_DEBUG, false>(nullptr, "{}", "success check libs loaded");
//   do_init();
// }

void do_preinit()
{
  andutils::init();
  file_manager::init();
  bass_manager::init();
  logger::init();
  compat::init();
  
  void* handle = dlopen(compat::gtasa_name.c_str(), RTLD_LAZY);
  logger::log<logger::LV_DEBUG, false>(nullptr, "dlopen {} ptr {}", compat::gtasa_name.c_str(), handle);
  logger::log<logger::LV_SYSTEM, false>(nullptr, "{}", "akdjaslkdas");
  if (!check_libs_via_dlopen())
    std::thread { init_thread }.detach(); // Do async loading
  else
    do_init(); // Do sync loading
}
}

extern "C" JNIEXPORT JNICALL jint JNI_OnLoad(JavaVM* vm, void* reserved)
{
  JNIEnv* env;
  vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
  andutils::jni::init_jni(env);
  do_preinit();
  return JNI_VERSION_1_6;
}

// ------ AML compat ------
AML_MYMOD(com.monetloader.aml, MonetLoader, PROJECT_VERSION_MAJOR, PROJECT_VERSION_MINOR, PROJECT_VERSION_PATCH, The MonetLoader Team)
// AML_NEEDGAME(com.rockstargames.gtasa)

AML_ENTRYPOINT()
{
  andutils::jni::init_jni(amlInterface->GetJNIEnvironment());
  do_preinit();
}