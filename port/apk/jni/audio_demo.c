/* audio_demo.c -- JNI glue for port/audio inside the APK.
 *
 * Two jobs, both independent of the engine:
 *
 *  1. JNI_OnLoad() installs the DirectSound playback backend *before* the
 *     guest creates its first IDirectSound8 buffer.  port/com reports every
 *     buffer/Play/SetVolume to that backend, and the port's mixer thread then
 *     plays those guest memory rings out of AAudio.  Installing here is what
 *     makes the engine path work even though the frozen CMakeLists never
 *     calls audio_init().
 *
 *  2. playBankSample(index) / audioDemoInit(root): the standalone path that
 *     plays one sample of the game's own Sbz1/Waves_N.xwc bank through AAudio,
 *     so a device build can be heard before the guest boots.  Also the
 *     equivalent of port/audio/tools/playtest.c, but inside the APK.
 *
 * BUILD GLUE (two lines, see port/audio/REPORT.md section 6):
 *   port/apk/tools/build_apk.py       -- copy audio_demo.c into build/jni_src
 *   port/apk/jni/target_extras.cmake  -- target_sources(enclave_port ...) and
 *                                        the audio/include include dir
 *
 * JAVA: the entry points are declared on org.enclave.port.EnclaveNative:
 *
 *   public static native boolean audioDemoInit(String root);   // null = derive
 *   public static native int     playBankSample(int index);    // -1 on failure
 *   public static native String  audioStats();                 // diagnostics
 */
#include <jni.h>
#include <android/log.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "audio_dsbridge.h"

#define TAG "enclave-audio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static int g_banks[4] = { AUDIO_INVALID, AUDIO_INVALID, AUDIO_INVALID,
                          AUDIO_INVALID };
static char g_root[512];

/* /proc/self/cmdline is "<package>:<process>" -- the app's own package name,
 * which is what Android's per-app external files dir is keyed on.  Avoids a
 * Java Context round-trip for a debug path that only has to find the banks. */
static void derive_root(char *out, unsigned cap) {
  FILE *f = fopen("/proc/self/cmdline", "rb");
  char pkg[256];
  unsigned n = 0;
  out[0] = 0;
  if (!f) return;
  n = (unsigned)fread(pkg, 1, sizeof pkg - 1, f);
  fclose(f);
  if (!n) return;
  pkg[n] = 0;
  { /* drop ":remote" suffixes */
    char *c = strchr(pkg, ':');
    if (c) *c = 0;
  }
  snprintf(out, cap, "/storage/emulated/0/Android/data/%s/files", pkg);
}

/* Open every bank that exists under <root>/Sbz1/.  Idempotent. */
static int open_banks(const char *root) {
  int i, opened = 0;
  for (i = 0; i < 4; i++) {
    char path[640];
    if (g_banks[i] >= 0) {
      opened++;
      continue;
    }
    snprintf(path, sizeof path, "%s/Sbz1/Waves_%d.xwc", root, i);
    g_banks[i] = audio_bank_open(path);
    if (g_banks[i] >= 0) {
      opened++;
      LOGI("bank %d opened: %s (%d samples)", i, path,
           audio_bank_samples(g_banks[i]));
    }
  }
  return opened;
}

static int play_longest(int bank, int loop) {
  int i, best = -1;
  double best_s = -1.0;
  if (bank < 0) return AUDIO_INVALID;
  for (i = 0; i < audio_bank_samples(bank); i++) {
    double s = audio_sound_seconds(audio_sound_id(bank, i));
    if (s > best_s) {
      best_s = s;
      best = i;
    }
  }
  if (best < 0) best = 0;
  LOGI("play_longest: bank %d sample %d '%s' %.3f s", bank, best,
       audio_bank_sample_name(bank, best), best_s);
  return audio_play(audio_sound_id(bank, best), 1.0f, 0.0f,
                    loop ? AUDIO_LOOP_ON : AUDIO_LOOP_OFF);
}

/* ====================================================================== */
/* JNI                                                                    */
/* ====================================================================== */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)vm;
  (void)reserved;
  /* Install first: the guest's DirectSound buffers can only be reported if the
   * backend is in place when CSoundSystem creates them.  No device, no guest
   * memory and no allocation are needed for this; the bridge finds guest
   * memory through the runtime's g_cpu on its first render. */
  audio_dsbridge_install();
  LOGI("JNI_OnLoad: DirectSound bridge installed (audio_init still pending)");
  return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveNative_audioDemoInit(JNIEnv *env, jclass cls,
                                                  jstring jroot) {
  int i, opened;
  (void)cls;
  if (g_root[0] == 0) {
    if (jroot) {
      const char *s = (*env)->GetStringUTFChars(env, jroot, NULL);
      if (s) {
        snprintf(g_root, sizeof g_root, "%s", s);
        (*env)->ReleaseStringUTFChars(env, jroot, s);
      }
    }
    if (g_root[0] == 0) derive_root(g_root, sizeof g_root);
  }
  LOGI("audioDemoInit: root=%s", g_root[0] ? g_root : "(none)");
  if (audio_init(48000, 2) != 0) {
    LOGE("audioDemoInit: audio_init() failed (no AAudio device)");
    return JNI_FALSE;
  }
  audio_dsbridge_install();
  opened = open_banks(g_root);
  if (!opened) {
    LOGE("audioDemoInit: no .xwc banks under %s/Sbz1 (push them with "
         "port/apk/tools/push_data.py)", g_root);
    return JNI_FALSE;
  }
  for (i = 0; i < 4; i++)
    if (g_banks[i] >= 0) {
      play_longest(g_banks[i], AUDIO_LOOP_OFF);
      break;
    }
  return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveNative_playBankSample(JNIEnv *env, jclass cls,
                                                   jint index) {
  int i, voice = AUDIO_INVALID;
  (void)env;
  (void)cls;
  if (!audio_is_initialised() && audio_init(48000, 2) != 0) return AUDIO_INVALID;
  if (g_root[0] == 0) {
    derive_root(g_root, sizeof g_root);
    open_banks(g_root);
  }
  for (i = 0; i < 4; i++) {
    int bank = g_banks[i];
    if (bank < 0) continue;
    if (index < 0) {
      voice = play_longest(bank, 0);
      if (voice != AUDIO_INVALID) return voice;
      continue;
    }
    if (index < audio_bank_samples(bank)) {
      voice = audio_play(audio_sound_id(bank, index), 1.0f, 0.0f,
                         AUDIO_LOOP_OFF);
      LOGI("playBankSample: bank %d sample %d '%s' -> voice %d", bank, index,
           audio_bank_sample_name(bank, index), voice);
      if (voice != AUDIO_INVALID) return voice;
    } else {
      index -= audio_bank_samples(bank);   /* flatten across banks */
    }
  }
  return AUDIO_INVALID;
}

JNIEXPORT jstring JNICALL
Java_org_enclave_port_EnclaveNative_audioStats(JNIEnv *env, jclass cls) {
  audio_stats st;
  audio_ds_stats ds;
  char buf[640];
  int i, banks = 0, samples = 0;
  (void)cls;
  audio_get_stats(&st);
  audio_dsbridge_get_stats(&ds);
  for (i = 0; i < 4; i++)
    if (g_banks[i] >= 0) {
      banks++;
      samples += audio_bank_samples(g_banks[i]);
    }
  snprintf(buf, sizeof buf,
           "device=%dHz/%dch backend_ok=%d banks=%d samples=%d "
           "frames=%u voices=%u/%u underruns=%u restarts=%u\n"
           "dsbridge: installed=%u tracked=%d active=%d plays=%u "
           "frames_mixed=%u wraps=%u ended=%u",
           audio_device_rate(), audio_device_channels(), st.backend_ok, banks,
           samples, st.frames_rendered, st.voices_started, st.voices_failed,
           st.underruns, st.stream_restarts, ds.installed, ds.tracked_buffers,
           ds.active_buffers, ds.plays, ds.frames_mixed, ds.wraps, ds.ended);
  return (*env)->NewStringUTF(env, buf);
}
