#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Fills dst with up to `frames` 16-bit stereo frames (L, R), returns how
 * many it had
 */
typedef int (*speaker_render_t)(int16_t *dst, int frames);

/* Stream stereo frames at `rate` Hz via the Waveshare ES8311 (dual mono).
 * Runs a task on core 0. Start/stop/load/save are control-task operations;
 * serialize them, and never invoke them from the render callback.
 * A repeated start of the same active, healthy stream is harmless.
 */
bool speaker_start(int rate, speaker_render_t render);

/* Cooperative stop. True confirms no further callback/codec accesses by
 * the worker and a successful close (or no active stream). False indicates
 * timeout or fault; no foreign task deletion or resource reclamation.
 * A successful stop permits reopening the retained codec.
 */
bool speaker_stop(void);

/* The volume (0-100, the setup screen's slider; the samples are scaled by
 * its square, so the slider feels even) and mute, both live. Kept in NVS
 * ("speaker", the same for every project on the board): speaker_load() at
 * boot, with the volume as a share of full scale (%) until one is saved;
 * speaker_save() writes them if they changed.
 */
void speaker_load(int default_percent);
int speaker_volume(void);
bool speaker_muted(void);
void speaker_set_volume(int volume);
void speaker_set_muted(bool muted);
void speaker_save(void);

/* Frames the speaker had to make up so far (the machine was late: an
 * underrun, heard as a small dropout)
 */
uint32_t speaker_missing_frames(void);
