/*
 * pp_audio_buffer_config.h
 *
 *  Created on: Sep 10, 2026
 *      Author: daniel_papa
 */

#ifndef SRC_PP_AUDIO_BUFFER_CONFIG_H_
#define SRC_PP_AUDIO_BUFFER_CONFIG_H_


#define AUDIO_LEN 		120
#define H_AUDIO_LEN 	(AUDIO_LEN / 2)

#define AUDIO_SAMPLE_RATE_HZ          48000U
#define AUDIO_RECORDING_TIME_LIMIT_S  30U
#define AUDIO_RECORDING_SAMPLE_COUNT \
    (AUDIO_SAMPLE_RATE_HZ * AUDIO_RECORDING_TIME_LIMIT_S)

/* Live capture queue: about 170 ms at 48 kHz, independent of stored audio. */
#define AUDIO_LIVE_QUEUE_SAMPLES 8192U
#define AUDIO_LIVE_PACKET_SAMPLES 512U

/* Optional explicit Start call from StartDefaultTask() for testing the API.
 * Leave disabled to wait for the touchscreen or another command client. */
#ifndef AUDIO_RECORDING_STARTUP_TEST
#define AUDIO_RECORDING_STARTUP_TEST 0U
#endif


#endif /* SRC_PP_AUDIO_BUFFER_CONFIG_H_ */
