/*
 * Copyright (c) 2013 - 2016, The Linux Foundation. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *   * Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above
 *     copyright notice, this list of conditions and the following
 *     disclaimer in the documentation and/or other materials provided
 *     with the distribution.
 *   * Neither the name of The Linux Foundation nor the names of its
 *     contributors may be used to endorse or promote products derived
 *     from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
 * OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#define LOG_TAG "audio_hw_tfa98xx_feedback"
/*#define LOG_NDEBUG 0*/
#define LOG_NDDEBUG 0

#include <errno.h>
#include <math.h>
#include <cutils/log.h>
#include <fcntl.h>
#include <dirent.h>
#include "audio_hw.h"
#include "platform.h"
#include "platform_api.h"
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <cutils/properties.h>
#include "audio_extn.h"


#ifdef TFA98XX_ENABLED

static struct pcm_config pcm_config_tfa98xx_fb = {
    .channels = 2,
    .rate = 48000,
    .period_size = 256,
    .period_count = 4,
    .format = PCM_FORMAT_S16_LE,
    .start_threshold = 0,
    .stop_threshold = INT_MAX,
    .avail_min = 0,
};

/* The primary HAL serializes speaker transitions under adev->lock. */
static struct {
    struct audio_usecase usecase;
    struct pcm *pcm;
    bool active[SND_DEVICE_OUT_END];
} feedback;

static bool can_enable_feedback_on_device(snd_device_t snd_device)
{
    bool ret = false;

    if (snd_device == SND_DEVICE_OUT_SPEAKER ||
        snd_device == SND_DEVICE_OUT_SPEAKER_REVERSE ||
        snd_device == SND_DEVICE_OUT_SPEAKER_AND_ANC_HEADSET ||
        snd_device == SND_DEVICE_OUT_SPEAKER_AND_HDMI ||
        snd_device == SND_DEVICE_OUT_SPEAKER_AND_HEADPHONES ||
        snd_device == SND_DEVICE_OUT_SPEAKER_AND_LINE ||
        snd_device == SND_DEVICE_OUT_SPEAKER_AND_USB_HEADSET ||
        snd_device == SND_DEVICE_OUT_VOICE_SPEAKER ||
        snd_device == SND_DEVICE_OUT_VOICE_SPEAKER_2 ) {
        ret = true;
    }

    return ret;
}

bool audio_extn_tfa98xx_is_feedback(const struct audio_usecase *usecase)
{
    return usecase == &feedback.usecase;
}

static void stop_feedback(struct audio_device *adev)
{
    struct audio_usecase *uc = &feedback.usecase;

    if (feedback.pcm) {
        pcm_close(feedback.pcm);
        feedback.pcm = NULL;
    }
    list_remove(&uc->list);
    disable_audio_route(adev, uc);
    disable_snd_device(adev, uc->in_snd_device);
}

void audio_extn_tfa98xx_deinit(struct audio_device *adev)
{
    if (feedback.pcm) {
        memset(feedback.active, 0, sizeof(feedback.active));
        stop_feedback(adev);
    }
}

int audio_extn_tfa98xx_start_feedback(struct audio_device *adev,
                                     snd_device_t snd_device)
{
    struct audio_usecase *uc = &feedback.usecase;
    int pcm_id, ret;

    if (!can_enable_feedback_on_device(snd_device))
        return 0;
    if (!adev)
        return -EINVAL;

    /* Generic speaker protection owns the same calibration usecase. */
    if (audio_extn_spkr_prot_is_enabled())
        return 0;

    if (feedback.pcm) {
        feedback.active[snd_device] = true;
        return 0;
    }

    if (get_usecase_from_list(adev, USECASE_AUDIO_SPKR_CALIB_TX))
        return -EBUSY;

    pcm_id = platform_get_pcm_device_id(USECASE_AUDIO_SPKR_CALIB_TX, PCM_CAPTURE);
    if (pcm_id < 0)
        return -ENODEV;

    *uc = (struct audio_usecase) {
        .id = USECASE_AUDIO_SPKR_CALIB_TX,
        .type = PCM_CAPTURE,
        .in_snd_device = SND_DEVICE_IN_CAPTURE_VI_FEEDBACK,
        .out_snd_device = SND_DEVICE_NONE,
    };
    list_init(&uc->device_list);
    list_add_tail(&adev->usecase_list, &uc->list);

    ret = enable_snd_device(adev, uc->in_snd_device);
    if (ret) {
        list_remove(&uc->list);
        return ret;
    }
    ret = enable_audio_route(adev, uc);
    if (ret)
        goto error;

    feedback.pcm = pcm_open(adev->snd_card, pcm_id, PCM_IN, &pcm_config_tfa98xx_fb);
    if (!feedback.pcm || !pcm_is_ready(feedback.pcm)) {
        ALOGE("%s: cannot open PCM %d: %s", __func__, pcm_id,
              feedback.pcm ? pcm_get_error(feedback.pcm) : "no handle");
        ret = -EIO;
        goto error;
    }
    ret = pcm_start(feedback.pcm);
    if (ret < 0) {
        ALOGE("%s: cannot start PCM %d: %s", __func__, pcm_id,
              pcm_get_error(feedback.pcm));
        goto error;
    }

    feedback.active[snd_device] = true;
    return 0;

error:
    stop_feedback(adev);
    return ret;
}

void audio_extn_tfa98xx_stop_feedback(struct audio_device *adev,
                                     snd_device_t snd_device)
{
    if (!adev || !can_enable_feedback_on_device(snd_device) ||
        !feedback.active[snd_device])
        return;

    feedback.active[snd_device] = false;
    for (int i = 0; i < SND_DEVICE_OUT_END; i++) {
        if (feedback.active[i])
            return;
    }
    stop_feedback(adev);
}

#endif /*TFA98XX_ENABLED*/
