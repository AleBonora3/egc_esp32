#include "ecg_detector.h"

#include <stdio.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

// Il flusso contiene counts int32 little-endian. INT32_MIN separa due tratti.
static bool write_peak(const ecg_beat_t *beat)
{
    return fwrite(&beat->index, sizeof(beat->index), 1, stdout) == 1;
}

int main(void)
{
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) < 0 ||
        _setmode(_fileno(stdout), _O_BINARY) < 0) {
        return 1;
    }
#endif
    ecg_detector_t detector = {0};
    ecg_beat_t beat;
    int32_t sample;
    uint64_t index = 0;
    while (fread(&sample, sizeof(sample), 1, stdin) == 1) {
        if (sample == INT32_MIN) {
#ifndef ECG_REPLAY_LEGACY
            while (ecg_detector_finish(&detector, &beat)) {
                if (!write_peak(&beat)) {
                    return 1;
                }
            }
#endif
            detector = (ecg_detector_t){0};
        } else if (ecg_detector_feed(&detector, index, sample, &beat) && !write_peak(&beat)) {
            return 1;
        }
        ++index;
    }
    while (ecg_detector_finish(&detector, &beat)) {
        if (!write_peak(&beat)) {
            return 1;
        }
    }
    return ferror(stdin) || fflush(stdout) == EOF;
}
