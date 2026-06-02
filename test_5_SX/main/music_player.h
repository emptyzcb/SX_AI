/**
 * @file music_player.h
 * @brief Music Radio MP3 playback module
 *
 * Downloads MP3 from URL via HTTP, decodes with minimp3,
 * resamples to 16kHz, and streams to I2S output.
 */
#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSIC_STATE_IDLE = 0,
    MUSIC_STATE_DOWNLOADING,
    MUSIC_STATE_PLAYING,
    MUSIC_STATE_FINISHED,
    MUSIC_STATE_ERROR
} music_player_state_t;

typedef void (*music_player_callback_t)(music_player_state_t state,
                                        const char *detail,
                                        void *user_data);

/** Allocate PSRAM buffers. Call once at startup. */
esp_err_t music_player_init(void);

/** Start async playback of an MP3 URL.
 *  Returns immediately; callback notifies state transitions. */
esp_err_t music_player_play(const char *url,
                            music_player_callback_t callback,
                            void *user_data);

/** Stop playback (safe from any context). */
void music_player_stop(void);

/** Check if currently playing or downloading. */
bool music_player_is_playing(void);

/** Get current state. */
music_player_state_t music_player_get_state(void);

#ifdef __cplusplus
}
#endif

#endif /* MUSIC_PLAYER_H */
