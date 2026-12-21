#include "algorithm.h"

#define INPUT_PCM "iipb_input.pcm"

/* Each S16LE frame contains USB 1..6 followed by the left and right reference. */
static void process_block(const void *input, void *output, size_t frames, void *user)
{
    struct algorithm *algo = user;
    const int16_t *in = input;
    int16_t *out = output;
    const size_t frame_bytes = DSP_INPUT_CHANNELS * sizeof(*in);

    /* Open only on the first block, after graph startup. */
    if (!algo->recording_started)
    {
        algo->recording_started = true;
        algo->pcm = fopen(INPUT_PCM, "wb");
        if (!algo->pcm)
            perror(INPUT_PCM);
    }
    if (algo->pcm && fwrite(input, frame_bytes, frames, algo->pcm) != frames)
    {
        perror(INPUT_PCM);
        algorithm_close(algo);
    }

    /* Use USB channel 1 until the vendor supplies the mono processor. */
    for (size_t i = 0; i < frames; ++i)
        out[i] = in[i * DSP_INPUT_CHANNELS];
}

ae_status algorithm_create(ae_center *audio, struct algorithm *algo, ae_node *out)
{
    return ae_create_dsp(audio, DSP_NAME, RATE, DSP_INPUT_CHANNELS, 1, AE_S16LE, process_block, algo, out);
}

void algorithm_close(struct algorithm *algo)
{
    if (algo->pcm && fclose(algo->pcm) != 0)
        perror(INPUT_PCM);
    algo->pcm = NULL;
}
