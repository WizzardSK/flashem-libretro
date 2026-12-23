/* -------------------------------------------------------------------------
 *  FlashEm - libretro front end
 *
 *  The emulator is already shaped for this: vflash_run_frame() advances one
 *  frame, vflash_get_framebuffer() hands back 320x240 ARGB8888, and
 *  vflash_set_input() takes a button mask. What the core adds is the frontend
 *  side of those three, plus draining the audio ring buffer that the standalone
 *  build lets SDL pull from a callback.
 *
 *  needs_fullpath: vflash_create() opens the disc itself, by path.
 * ---------------------------------------------------------------------- */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef FLASHEM_JIT
#include "jit.h"
#endif
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#include "libretro.h"
#include "libretro_vfs.h"
#include "vflash.h"
#include "audio.h"

#define FLASHEM_FPS          60.0
#define FLASHEM_SAMPLE_RATE  ((double)AUDIO_SAMPLE_RATE)

/* Up to two frames of stereo, allowing bounded emulation timing jitter. */
#define FLASHEM_AUDIO_MAX    ((AUDIO_SAMPLE_RATE / 30) * 2)

static retro_environment_t   environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_t  audio_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t    input_poll_cb;
static retro_input_state_t   input_state_cb;
static retro_log_printf_t    log_cb;

static VFlash *s_vf;
static int16_t s_audio[FLASHEM_AUDIO_MAX];
static uint32_t s_audio_count, s_audio_offset;

/* Preserve samples a frontend did not accept; never split stereo frames. */
static void flashem_audio_output(Audio *audio)
{
   if (!audio || (!audio_batch_cb && !audio_cb)) return;
   if (s_audio_offset == s_audio_count)
   {
      s_audio_count = audio_pull_samples(audio, s_audio, FLASHEM_AUDIO_MAX);
      s_audio_offset = 0;
   }
   uint32_t frames = (s_audio_count - s_audio_offset) / 2;
   if (!frames) return;
   if (audio_batch_cb)
   {
      size_t used = audio_batch_cb(s_audio + s_audio_offset, frames);
      if (used > frames) used = frames;
      s_audio_offset += (uint32_t)used * 2;
   }
   else
   {
      while (s_audio_offset < s_audio_count)
      {
         audio_cb(s_audio[s_audio_offset], s_audio[s_audio_offset + 1]);
         s_audio_offset += 2;
      }
   }
}

static void fallback_log(enum retro_log_level level, const char *fmt, ...)
{
   (void)level;
   (void)fmt;
}

void retro_set_environment(retro_environment_t cb)
{
   static const struct retro_controller_description pad[] = {
      { "V.Flash Controller", RETRO_DEVICE_JOYPAD },
      { NULL, 0 },
   };
   static const struct retro_controller_info ports[] = {
      { pad, 1 },
      { NULL, 0 },
   };
   /* Without content the console starts into its own menu, the drive empty,
    * as it was used with a memory card (mrdudz, #3). */
   bool no_content = true;

   environ_cb = cb;
   /* A disc from a folder picked through Android's storage access
    * (saf://) is read through RetroArch's VFS */
   flashem_vfs_init(cb);

   /* The boot ROM, the console's language, which it keeps in its system
    * flash (hw.c), and the ARM9 on dynarmic or on the interpreter it started
    * with; one call, as SET_VARIABLES replaces what was set before */
   static const struct retro_variable vars[] = {
      { "flashem_bios", "Boot ROM (Restart); Automatic|70004.bin (German)|vflash_us.bin (US)" },
      { "flashem_language", "Console Language (Restart); Boot ROM's own|English (US)|English (UK)|French|Spanish|German|Dutch" },
#ifdef FLASHEM_JIT
      { "flashem_cpu", "CPU Emulation (Restart); JIT|Interpreter" },
#endif
      { NULL, NULL },
   };

   cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_content);
   cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
   cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void*)vars);
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { audio_cb = cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

void retro_init(void)
{
   struct retro_log_callback log;

   log_cb = fallback_log;
   if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
      log_cb = log.log;
#ifdef FLASHEM_JIT
   log_cb(RETRO_LOG_INFO, "FlashEm: JIT %s\n", jit_probe());
#endif
}

void retro_deinit(void)
{
   s_audio_count = s_audio_offset = 0;
   if (s_vf)
   {
      vflash_destroy(s_vf);
      s_vf = NULL;
   }
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

/* The release workflow writes the tag here (and into the .info's
 * display_version) before it builds; a build from a checkout says this. */
#ifndef FLASHEM_VERSION
#define FLASHEM_VERSION "0.7"
#endif

void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name     = "FlashEm";
   info->library_version  = FLASHEM_VERSION;
   info->need_fullpath    = true;
   info->valid_extensions = "cue|bin|iso";
   info->block_extract    = true;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   memset(info, 0, sizeof(*info));
   info->geometry.base_width   = VFLASH_SCREEN_W;
   info->geometry.base_height  = VFLASH_SCREEN_H;
   info->geometry.max_width    = VFLASH_FB_MAX_W;
   info->geometry.max_height   = VFLASH_FB_MAX_H;
   info->geometry.aspect_ratio = 4.0f / 3.0f;
   info->timing.fps            = FLASHEM_FPS;
   info->timing.sample_rate    = FLASHEM_SAMPLE_RATE;
}

void retro_set_controller_port_device(unsigned port, unsigned device)
{
   (void)port;
   (void)device;
}

void retro_reset(void)
{
   /* The emulator has no reset entry point of its own yet; the disc path is
    * not kept here either, so say so rather than pretend a reset happened. */
   log_cb(RETRO_LOG_WARN, "FlashEm: reset is not implemented yet\n");
}

static uint32_t flashem_poll_buttons(void)
{
   static const struct { unsigned id; uint32_t mask; } map[] = {
      { RETRO_DEVICE_ID_JOYPAD_UP,     VFLASH_BTN_UP     },
      { RETRO_DEVICE_ID_JOYPAD_DOWN,   VFLASH_BTN_DOWN   },
      { RETRO_DEVICE_ID_JOYPAD_LEFT,   VFLASH_BTN_LEFT   },
      { RETRO_DEVICE_ID_JOYPAD_RIGHT,  VFLASH_BTN_RIGHT  },
      { RETRO_DEVICE_ID_JOYPAD_A,      VFLASH_BTN_RED    },
      { RETRO_DEVICE_ID_JOYPAD_B,      VFLASH_BTN_YELLOW },
      { RETRO_DEVICE_ID_JOYPAD_X,      VFLASH_BTN_GREEN  },
      { RETRO_DEVICE_ID_JOYPAD_Y,      VFLASH_BTN_BLUE   },
      { RETRO_DEVICE_ID_JOYPAD_START,  VFLASH_BTN_ENTER  },
      { RETRO_DEVICE_ID_JOYPAD_SELECT, VFLASH_BTN_EXIT   },
      { RETRO_DEVICE_ID_JOYPAD_L,      VFLASH_BTN_L      },
      { RETRO_DEVICE_ID_JOYPAD_R,      VFLASH_BTN_R      },
      { RETRO_DEVICE_ID_JOYPAD_L3,     VFLASH_BTN_STICK  },
      { RETRO_DEVICE_ID_JOYPAD_L2,     VFLASH_BTN_QUESTION },
      { RETRO_DEVICE_ID_JOYPAD_R2,     VFLASH_BTN_BOOK   },
   };
   /* A-D: the RetroPad has no buttons left for them, so keys 1-4 */
   static const struct { unsigned key; uint32_t mask; } keys[] = {
      { RETROK_1, VFLASH_BTN_A }, { RETROK_2, VFLASH_BTN_B },
      { RETROK_3, VFLASH_BTN_C }, { RETROK_4, VFLASH_BTN_D },
      /* the console's own buttons, on keys RetroArch's hotkeys leave alone */
      { RETROK_5, VFLASH_BTN_CON_PLAY }, { RETROK_6, VFLASH_BTN_CON_STOP },
      { RETROK_7, VFLASH_BTN_CON_FORWARD }, { RETROK_8, VFLASH_BTN_CON_VOL_DOWN },
      { RETROK_9, VFLASH_BTN_CON_VOL_UP }, { RETROK_HOME, VFLASH_BTN_CON_POWER_ON },
      { RETROK_END, VFLASH_BTN_CON_POWER_OFF },
   };
   uint32_t buttons = 0;
   size_t i;

   if (!input_state_cb)
      return 0;

   for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
   {
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, map[i].id))
         buttons |= map[i].mask;
   }
   for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
   {
      if (input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, keys[i].key))
         buttons |= keys[i].mask;
   }

   return buttons;
}

/* The console's power and play LEDs, as LEDs 0 and 1 of RetroArch's LED
 * driver (Settings > LEDs) and in the log, when they change */
static void flashem_update_leds(void)
{
   static struct retro_led_interface led;
   static int asked;
   static unsigned last = ~0u;
   unsigned l = vflash_leds(s_vf);

   if (!asked)
   {
      asked = 1;
      if (!environ_cb || !environ_cb(RETRO_ENVIRONMENT_GET_LED_INTERFACE, &led))
         led.set_led_state = NULL;
   }
   if (l == last)
      return;
   if (led.set_led_state)
   {
      led.set_led_state(0, (l & VFLASH_LED_POWER) ? 1 : 0);
      led.set_led_state(1, (l & VFLASH_LED_PLAY) ? 1 : 0);
   }
   if (log_cb)
      log_cb(RETRO_LOG_INFO, "[flashem] LEDs: power %s, play %s\n",
             (l & VFLASH_LED_POWER) ? "on" : "off", (l & VFLASH_LED_PLAY) ? "on" : "off");
   last = l;
}

void retro_run(void)
{
   uint32_t *fb;
   Audio    *audio;

   if (!s_vf)
      return;

   if (input_poll_cb)
      input_poll_cb();

   vflash_set_input(s_vf, flashem_poll_buttons());
   flashem_update_leds();
   audio = (Audio*)vflash_get_audio(s_vf);
   int accelerated = vflash_fast_booting(s_vf);
   audio_set_discard(audio, accelerated);
   vflash_run_frame(s_vf);
   /* Fast boot: while the ROM is still starting the game, fit as many
    * frames into this one as ~12 ms allows. */
   if (vflash_fast_booting(s_vf))
   {
      clock_t until = clock() + CLOCKS_PER_SEC * 12 / 1000;
      while (vflash_fast_booting(s_vf) && clock() < until)
         vflash_run_frame(s_vf);
   }

   fb = vflash_get_framebuffer(s_vf);
   if (fb && video_cb)
   {
      int w, h;
      vflash_get_screen_size(s_vf, &w, &h);
      video_cb(fb, (unsigned)w, (unsigned)h, (size_t)w * sizeof(uint32_t));
   }

   if (accelerated)
   {
      /* One silent frontend frame, regardless of how many boot frames ran.
       * Also discard any partially accepted batch from the previous call. */
      audio_set_discard(audio, 0);
      memset(s_audio, 0, sizeof(s_audio));
      s_audio_offset = 0;
      s_audio_count = (AUDIO_SAMPLE_RATE / 60) * AUDIO_CHANNELS;
   }
   flashem_audio_output(audio);
}

static char s_memcard_path[1100];
static char s_sysflash_path[1100];

/* mkdir -p for the one level the card needs */
static void path_mkdir(const char *dir)
{
#ifdef _WIN32
   _mkdir(dir);
#else
   mkdir(dir, 0755);
#endif
}

bool retro_load_game(const struct retro_game_info *game)
{
   s_audio_count = s_audio_offset = 0;
   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;

   static const struct retro_input_descriptor desc[] = {
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,    "Up" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,  "Down" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,  "Left" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,     "Red" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,     "Yellow" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,     "Green" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,     "Blue" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "OK" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Exit" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,     "Left Shoulder" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,     "Right Shoulder" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,    "Stick Button" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,    "Question" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,    "Book" },
      { 0, 0, 0, 0, NULL },
   };

   const char *disc = game && game->path && *game->path ? game->path : NULL;

   /* XRGB8888 because that is what the framebuffer already is; a frontend that
    * refuses it has nothing to draw. */
   if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
   {
      log_cb(RETRO_LOG_ERROR, "FlashEm: the frontend refused XRGB8888\n");
      return false;
   }

   environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*)desc);

   /* The boot ROM is required - the machine boots from it - and belongs in the
    * frontend's system directory, not whatever the working directory is. */
   {
      const char *sysdir = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sysdir) && sysdir)
      {
         vflash_set_bios_dir(sysdir);
         log_cb(RETRO_LOG_INFO, "FlashEm: looking for the boot ROM in '%s'\n", sysdir);
      }
   }
   /* Automatic: the first of them found */
   {
      struct retro_variable var = { "flashem_bios", NULL };
      char name[64] = "";
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
          && strcmp(var.value, "Automatic"))
      {
         char *space;
         snprintf(name, sizeof(name), "%s", var.value);
         if ((space = strchr(name, ' ')))
            *space = '\0';
      }
      vflash_set_bios_name(name);
   }

#ifdef FLASHEM_JIT
   {
      struct retro_variable var = { "flashem_cpu", NULL };
      jit_enabled = !(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
                      && !strcmp(var.value, "Interpreter"));
   }
#endif
   s_vf = vflash_create(disc);
   if (!s_vf && vflash_bad_rom())
   {
      static char text[1600];
      struct retro_message msg = { text, 480 };
      snprintf(text, sizeof(text), "Not a V.Flash boot ROM: %s", vflash_bad_rom());
      log_cb(RETRO_LOG_ERROR, "FlashEm: %s\n", text);
      environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &msg);
      return false;
   }
   if (!s_vf)
   {
      log_cb(RETRO_LOG_ERROR, "FlashEm: could not start '%s' - is the boot ROM "
             "(70004.bin or vflash_us.bin) in the system directory?\n", disc ? disc : "(no disc)");
      return false;
   }

   /* The console's system flash, where Bratz keeps the player's profile:
    * saves/flashem/sysflash.bin, before the language goes into it */
   {
      const char *savedir = NULL;
      s_sysflash_path[0] = '\0';
      if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &savedir) && savedir && *savedir)
      {
         char dir[1024];
         snprintf(dir, sizeof(dir), "%s/flashem", savedir);
         path_mkdir(dir);
         snprintf(s_sysflash_path, sizeof(s_sysflash_path), "%s/sysflash.bin", dir);
         if (!vflash_sysflash_load(s_vf, s_sysflash_path))
            log_cb(RETRO_LOG_WARN, "FlashEm: could not read system flash '%s'\n", s_sysflash_path);
      }
   }

   {
      static const char *const names[][2] = {
         { "English (US)", "en-us" }, { "English (UK)", "en-uk" }, { "French", "fr" },
         { "Spanish", "es" }, { "German", "de" }, { "Dutch", "nl" },
      };
      const char *lang = "bios";
      struct retro_variable var = { "flashem_language", NULL };
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (!strcmp(var.value, names[i][0]))
               lang = names[i][1];
      vflash_set_language(s_vf, lang);
   }

   /* The memory card: one card, as on the console, whatever disc is in -
    * saves/flashem/memcard.bin, blank until something writes to it. A card
    * made with vtech-tools' bootcard goes there too. */
   {
      const char *savedir = NULL;
      s_memcard_path[0] = '\0';
      if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &savedir) && savedir && *savedir)
      {
         char dir[1024];
         snprintf(dir, sizeof(dir), "%s/flashem", savedir);
         path_mkdir(dir);
         snprintf(s_memcard_path, sizeof(s_memcard_path), "%s/memcard.bin", dir);
         if (vflash_memcard_load(s_vf, s_memcard_path))
            log_cb(RETRO_LOG_INFO, "FlashEm: memory card '%s'\n", s_memcard_path);
         else
            log_cb(RETRO_LOG_WARN, "FlashEm: could not read memory card '%s'\n", s_memcard_path);
      }
   }

   /* No device to open here - the samples go out through retro_run - but the
    * emulator gates WAV playback on the audio being live, so say that it is. */
   audio_init_external((Audio*)vflash_get_audio(s_vf));

   log_cb(RETRO_LOG_INFO, "FlashEm: loaded '%s'\n", disc ? disc : "(no disc, the console's menu)");
   return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info *info,
                             size_t num)
{
   (void)type;
   (void)info;
   (void)num;
   return false;
}

void retro_unload_game(void)
{
   s_audio_count = s_audio_offset = 0;
   if (s_vf)
   {
      if (s_memcard_path[0] && !vflash_memcard_save(s_vf, s_memcard_path))
         log_cb(RETRO_LOG_ERROR, "FlashEm: could not write memory card '%s'\n", s_memcard_path);
      if (s_sysflash_path[0] && !vflash_sysflash_save(s_vf, s_sysflash_path))
         log_cb(RETRO_LOG_ERROR, "FlashEm: could not write system flash '%s'\n", s_sysflash_path);
      vflash_destroy(s_vf);
      s_vf = NULL;
   }
}

unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

/* Save states (and with them rewind and run-ahead): the whole machine, see
 * vflash_state_save. A state loads only into the same build of the core. */
size_t retro_serialize_size(void) { return s_vf ? vflash_state_size(s_vf) : 0; }
bool retro_serialize(void *data, size_t size)
{
   return s_vf && vflash_state_save(s_vf, data, size);
}
bool retro_unserialize(const void *data, size_t size)
{
   if (!s_vf || !vflash_state_load(s_vf, data, size))
      return false;
   s_audio_count = s_audio_offset = 0;
   return true;
}

void *retro_get_memory_data(unsigned id) { (void)id; return NULL; }
size_t retro_get_memory_size(unsigned id) { (void)id; return 0; }

void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
   (void)index;
   (void)enabled;
   (void)code;
}
