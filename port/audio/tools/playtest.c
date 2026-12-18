/* playtest.c -- standalone .xwc -> AAudio player for the phone (no engine, no
 * JNI, no APK changes).
 *
 * It is the "can we hear it today" path: it opens one of the game's own
 * Sbz1/Waves_*.xwc banks, decodes one sample with the port's mixer and plays it
 * out of AAudio, exactly the code the engine will use once it reaches
 * CSoundSystem.  Built and deployed by port/audio/tools/device_audio_check.py:
 *
 *   adb shell /data/local/tmp/enclave_audio_test/audio_playtest \
 *       /data/local/tmp/enclave_audio_test/Waves_0.xwc 0 6
 *
 * Arguments: <bank.xwc> [sample index | sample name] [seconds]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "audio_platform.h"

int main(int argc, char **argv) {
  int bank, voice = AUDIO_INVALID, index = -1, i;
  double seconds = 6.0;
  int loops;
  audio_stats st;
  const char *name = NULL;

  if (argc < 2) {
    fprintf(stderr,
            "usage: %s <Waves_N.xwc> [sample-index|sample-name] [seconds]\n",
            argv[0]);
    return 2;
  }
  if (audio_init(48000, 2) != 0) {
    fprintf(stderr, "audio_playtest: audio_init() failed (no AAudio device?)\n");
    return 3;
  }
  printf("audio_playtest: device %d Hz, %d ch\n", audio_device_rate(),
         audio_device_channels());
  fflush(stdout);

  bank = audio_bank_open(argv[1]);
  if (bank < 0) {
    fprintf(stderr, "audio_playtest: cannot open bank '%s'\n", argv[1]);
    return 4;
  }
  printf("audio_playtest: bank %d = %s, %d samples\n", bank,
         audio_bank_path(bank), audio_bank_samples(bank));

  if (argc > 2) {
    if (!strcmp(argv[2], "list")) {
      for (i = 0; i < audio_bank_samples(bank); i++) {
        int sid = audio_sound_id(bank, i);
        printf("  %5d  %-28s %6d Hz %d ch %8.3f s\n", i,
               audio_bank_sample_name(bank, i), audio_sound_rate(sid),
               audio_sound_channels(sid), audio_sound_seconds(sid));
      }
      audio_shutdown();
      return 0;
    }
    index = atoi(argv[2]);
    if (index <= 0 && argv[2][0] && (argv[2][0] < '0' || argv[2][0] > '9')) {
      index = audio_sound_find(bank, argv[2]);
      if (index >= 0) index = audio_sound_index(index);
    }
  }
  if (argc > 3) seconds = atof(argv[3]);
  if (index < 0) {
    /* the longest sample: the best audible proof that the path works */
    double best = 0.0;
    int best_i = 0;
    for (i = 0; i < audio_bank_samples(bank); i++) {
      double s = audio_sound_seconds(audio_sound_id(bank, i));
      if (s > best) {
        best = s;
        best_i = i;
      }
    }
    index = best_i;
  }
  if (index >= audio_bank_samples(bank)) {
    fprintf(stderr, "audio_playtest: index %d out of range (bank has %d)\n",
            index, audio_bank_samples(bank));
    return 5;
  }
  name = audio_bank_sample_name(bank, index);
  voice = audio_play(audio_sound_id(bank, index), 1.0f, 0.0f, AUDIO_LOOP_OFF);
  printf("audio_playtest: sample %d '%s' %d Hz %d ch %.2f s -> voice %d\n",
         index, name ? name : "?", audio_sound_rate(audio_sound_id(bank, index)),
         audio_sound_channels(audio_sound_id(bank, index)),
         audio_sound_seconds(audio_sound_id(bank, index)), voice);
  fflush(stdout);
  if (voice == AUDIO_INVALID) {
    fprintf(stderr, "audio_playtest: audio_play() refused the voice\n");
    return 6;
  }

  /* 10 ms guest-side ticks, just like the engine's frame hook */
  loops = (int)(seconds * 100.0);
  for (i = 0; i < loops; i++) {
    audio_sleep_ms(10);
    audio_update();
    if (!audio_voice_active(voice) && i > 20) break;
    if ((i % 50) == 0) {
      audio_get_stats(&st);
      printf("  t=%4d ms  rendered=%u frames  underruns=%u  backend=%d/%d Hz\n",
             i * 10, st.frames_rendered, st.underruns, st.backend_ok,
             st.backend_rate);
      fflush(stdout);
    }
  }

  audio_get_stats(&st);
  printf("audio_playtest: stats frames_rendered=%u voices_started=%u "
         "voices_failed=%u voices_finished=%u underruns=%u restarts=%u "
         "backend_ok=%d rate=%d ch=%d active=%d\n",
         st.frames_rendered, st.voices_started, st.voices_failed,
         st.voices_finished, st.underruns, st.stream_restarts, st.backend_ok,
         st.backend_rate, st.backend_channels, st.active_voices);
  audio_shutdown();
  if (st.frames_rendered == 0) {
    fprintf(stderr, "audio_playtest: FAILED - the mixer rendered nothing\n");
    return 7;
  }
  if (!st.backend_ok) {
    fprintf(stderr, "audio_playtest: FAILED - no output device\n");
    return 8;
  }
  printf("audio_playtest: OK\n");
  return 0;
}
