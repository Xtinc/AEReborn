#include "aereborn.h"
#include <stdio.h>

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "Usage: play_wav FILE.wav\n");
        return 1;
    }

    ae_center *audio = NULL;
    ae_node player, speaker;
    ae_status status = ae_create(0, 0, &audio);
    if (status == AE_OK)
        status = ae_create_player(audio, 48000, 2, NULL, &player);
    if (status == AE_OK)
        status = ae_create_odev(audio, NULL, &speaker);
    if (status == AE_OK)
        status = ae_connect(audio, player, speaker);
    if (status == AE_OK)
        status = ae_start(audio);
    if (status == AE_OK)
        status = ae_play(audio, player, argv[1], 0, false, 1.0f);

    if (status == AE_OK)
    {
        puts("Press Enter to stop.");
        getchar();
    }
    else
        fprintf(stderr, "%s\n", ae_strerror(status));

    ae_destroy(audio);
    return status == AE_OK ? 0 : 1;
}
