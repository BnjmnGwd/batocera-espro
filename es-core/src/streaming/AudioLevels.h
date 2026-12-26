#pragma once
#ifndef ES_CORE_STREAMING_AUDIO_LEVELS_H
#define ES_CORE_STREAMING_AUDIO_LEVELS_H

// How loud the music is right now in AudioLevels::BANDS frequency bands (0..1, low to high), taken from the
// monitor of the default output (what is played, whoever plays it : Spotify, Kodi, ES's own music).
// A helper process (parec, or pw-record) records it and a thread reads and analyses what it writes.
// It only runs while someone calls request() : it stops two seconds after the last call.
class AudioLevels
{
public:
	static const int BANDS = 9;

	// Asks for levels (call it every frame while a theme shows the equaliser). Starts the capture if needed.
	static void request();

	// True when the capture works and delivers audio data (silence included)
	static bool isLive();

	static float get(int band);
};

#endif
