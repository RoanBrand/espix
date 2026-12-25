/* The board's I2S codec (the S31 coreboard's ES8311), for the audio engine. */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Publish the codec's speaker and microphone. The chip is opened on first use. */
esp_err_t espix_i2s_init(void);

#ifdef __cplusplus
}
#endif
