/*
 * Radio Player - C API wrapper around RadioService
 * Provides the C-compatible interface used by webserver.c and board code
 */
#ifndef RADIO_PLAYER_H
#define RADIO_PLAYER_H

#ifdef __cplusplus
extern "C" {
#endif

// Radio states
enum RadioPlayerState {
    RADIO_STATE_STOPPED = 0,
    RADIO_STATE_CONNECTING,
    RADIO_STATE_BUFFERING,
    RADIO_STATE_PLAYING,
    RADIO_STATE_ERROR
};

// Init/destroy
void RadioPlayer_Init(void* audio_codec);
void RadioPlayer_Deinit(void);

// Playback control
int  RadioPlayer_PlayStation(int index);
void RadioPlayer_Stop(void);
void RadioPlayer_Next(void);
void RadioPlayer_Previous(void);

// State queries
int  RadioPlayer_GetState(void);
int  RadioPlayer_GetCurrentStation(void);
const char* RadioPlayer_GetStationName(int index);
const char* RadioPlayer_GetStationDesc(int index);
int  RadioPlayer_GetStationCount(void);

// Volume
void RadioPlayer_SetVolumeGain(float gain);
float RadioPlayer_GetVolumeGain(void);

#ifdef __cplusplus
}
#endif

#endif // RADIO_PLAYER_H
