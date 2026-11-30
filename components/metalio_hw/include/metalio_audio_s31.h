/* SPDX-License-Identifier: Apache-2.0
 * Metalio S31 external BT audio chip + I2S Slave + NS4150B PA playback for IMA-ADPCM clips.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start asynchronous playback of a 16 kHz mono IMA-ADPCM buffer (4-byte header + nibbles).
bool metalio_audio_play_adpcm(const uint8_t *data, size_t len);
/// Stop any in-progress playback without tearing down I2S/UART mode.
void metalio_audio_stop(void);
/// Stop playback and release I2S channels & PA before sleep or leaving the app.
void metalio_audio_release(void);
bool metalio_audio_busy(void);
void metalio_audio_set_volume(int vol);
int metalio_audio_get_volume(void);

#ifdef __cplusplus
}
#endif
