// Sound of the apps, sent to the viewer.
#pragma once
void audio_start(void);     // also points apps started from now on at anywin's own sink
void audio_stop(void);
void audio_to(int who);     // the viewer that hears it
