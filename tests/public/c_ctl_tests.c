#include "aereborn.h"
#include "aereborn_ctl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                  \
    do                                                                               \
    {                                                                                \
        if (!(cond))                                                                 \
        {                                                                            \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                                \
        }                                                                            \
    } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 2 && argv[1] && argv[1][0] != '\0');
    const char *wav_path = argv[1];
    ae_center *audio = NULL;
    ae_ctl *invalid = NULL;
    const char *bad_ips[] = {"224.0.0.1", "255.255.255.255", "bad-ip"};
    for (size_t i = 0; i < sizeof(bad_ips) / sizeof(bad_ips[0]); ++i)
    {
        CHECK(ae_create(bad_ips[i], 0, 0, &audio) == AE_EPARAM && !audio);
        CHECK(ae_ctl_open(bad_ips[i], 1, &invalid) == AE_EPARAM && !invalid);
    }
    CHECK(ae_ctl_open("0.0.0.0", 1, &invalid) == AE_EPARAM && !invalid);
    CHECK(ae_create("0.0.0.0", 0, 0, &audio) == AE_OK);
    ae_destroy(audio);

    CHECK(ae_create(NULL, 0, 10, &audio) == AE_OK && audio != NULL);
    const uint16_t port = ae_diag_port(audio);
    CHECK(port != 0);

    ae_center *conflict = NULL;
    CHECK(ae_create("", port, 0, &conflict) == AE_IOFAILED && conflict == NULL);

    CHECK(ae_configure_network(audio, "127.0.0.1", 0, NULL) == AE_OK);
    ae_node mixer = 0, matrix = 0, player = 0, player_sink = 0, tx = 0, rx = 0, found = 0;
    const ae_map mono = {1, 1, NULL};
    const ae_spec stereo_pcm = {48000, 2, AE_S16LE};
    CHECK(ae_create_mixer(audio, 48000, 1, 2, &mixer) == AE_OK);
    CHECK(ae_create_matrix(audio, 48000, &mono, 1.0f, &matrix) == AE_OK);
    CHECK(ae_create_player(audio, 48000, 2, &player) == AE_OK);
    CHECK(ae_create_opull(audio, stereo_pcm, &player_sink) == AE_OK);
    CHECK(ae_create_onet(audio, 5, 48000, 1, AE_PCM, &tx) == AE_OK);
    CHECK(ae_create_inet(audio, 7, 48000, 1, &rx) == AE_OK);
    CHECK(ae_set_name(audio, mixer, "mix") == AE_OK);
    CHECK(ae_set_name(audio, matrix, "master") == AE_OK);
    CHECK(ae_set_name(audio, player, "player") == AE_OK);
    CHECK(ae_set_name(audio, tx, "master") == AE_DUPLICATE);
    CHECK(ae_set_name(audio, tx, "tx") == AE_OK);
    CHECK(ae_set_name(audio, rx, "rx") == AE_OK);
    CHECK(ae_find_node(audio, "master", &found) == AE_OK && found == matrix);
    CHECK(ae_find_node(audio, NULL, &found) == AE_EPARAM && found == matrix);
    CHECK(ae_connect(audio, rx, mixer) == AE_OK);
    CHECK(ae_connect(audio, mixer, matrix) == AE_OK);
    CHECK(ae_connect(audio, matrix, tx) == AE_OK);
    CHECK(ae_connect(audio, ae_port(player, 1), player_sink) == AE_OK);
    CHECK(ae_commit(audio) == AE_OK);

    /* NULL and error message checks. */
    CHECK(ae_ctl_create(NULL) == AE_EPARAM);
    CHECK(!ae_ctl_connected(NULL));
    CHECK(ae_ctl_connect(NULL, NULL, port) == AE_EPARAM);
    CHECK(ae_ctl_set_gain(NULL, "master", 0.5f) == AE_EPARAM);
    CHECK(ae_strerror(AE_OK) != NULL && ae_strerror(AE_ECONN) != NULL);

    ae_ctl *ctl = NULL;
    CHECK(ae_ctl_open(NULL, port, NULL) == AE_EPARAM);
    CHECK(ae_ctl_open(NULL, port, &ctl) == AE_OK && ae_ctl_connected(ctl));
    ae_ctl *original = ctl;
    CHECK(ae_ctl_open(NULL, 0, &ctl) == AE_EPARAM && ctl == original && ae_ctl_connected(ctl));
    ae_ctl_destroy(ctl);
    ctl = NULL;
    CHECK(ae_ctl_create(&ctl) == AE_OK && ctl != NULL);
    CHECK(!ae_ctl_connected(ctl));
    CHECK(ae_ctl_set_gain(ctl, "master", 0.5f) == AE_ESTATE);

    CHECK(ae_ctl_set_imute(ctl, "mix", AE_PORT_AUTO, true) == AE_EPORT);
    CHECK(ae_ctl_connect(ctl, NULL, 0) == AE_EPARAM);
    CHECK(ae_ctl_connect(ctl, "", port) == AE_OK);
    CHECK(ae_ctl_connected(ctl));

    CHECK(ae_ctl_set_gain(ctl, NULL, 0.5f) == AE_EPARAM);
    CHECK(ae_ctl_set_gain(ctl, "", 0.5f) == AE_EPARAM);
    CHECK(ae_ctl_set_gain(ctl, "Master", 0.5f) == AE_ENODE);
    CHECK(ae_ctl_set_gain(ctl, "master", 0.5f) == AE_OK);
    CHECK(ae_ctl_set_gain(ctl, "mix", 0.5f) == AE_ETYPE);
    CHECK(ae_ctl_set_imute(ctl, "mix", 1, true) == AE_OK);
    CHECK(ae_ctl_set_imute(ctl, "mix", 1, false) == AE_OK);
    CHECK(ae_ctl_set_omute(ctl, "rx", 1, true) == AE_OK);
    CHECK(ae_ctl_set_omute(ctl, "rx", 1, false) == AE_OK);

    /* A rejected target must leave the existing connection usable. */
    CHECK(ae_ctl_connect(ctl, "0.0.0.0", port) == AE_EPARAM && ae_ctl_connected(ctl));
    CHECK(ae_ctl_set_gain(ctl, "master", 1.0f) == AE_OK);
    for (size_t i = 0; i < sizeof(bad_ips) / sizeof(bad_ips[0]); ++i)
    {
        const ae_net_destination invalid = {bad_ips[i], 19001, 7};
        CHECK(ae_add_net_destination(audio, tx, invalid) == AE_EPARAM);
        CHECK(ae_ctl_add_net_destination(ctl, "tx", invalid) == AE_EPARAM);
    }
    const ae_net_destination no_ip = {NULL, 19001, 7};
    const ae_net_destination no_port = {"127.0.0.1", 0, 7};
    CHECK(ae_add_net_destination(audio, tx, no_ip) == AE_EPARAM);
    CHECK(ae_ctl_add_net_destination(ctl, "tx", no_ip) == AE_EPARAM);
    CHECK(ae_remove_net_destination(audio, tx, no_port) == AE_EPARAM);
    CHECK(ae_ctl_remove_net_destination(ctl, "tx", no_port) == AE_EPARAM);

    const ae_net_destination dest = {"127.0.0.1", 19001, 7};
    const ae_net_destination other = {"127.0.0.1", 19002, 7};
    CHECK(ae_ctl_add_net_destination(ctl, "tx", dest) == AE_OK);
    CHECK(ae_ctl_add_net_destination(ctl, "tx", dest) == AE_DUPLICATE);
    CHECK(ae_ctl_remove_net_destination(ctl, "tx", other) == AE_ECONN);
    CHECK(ae_remove_net_destination(audio, tx, dest) == AE_OK);
    /* The caller may reuse the address buffer once the local call returns. */
    char address[] = "127.0.0.1";
    const ae_net_destination temporary = {address, dest.port, dest.token};
    CHECK(ae_add_net_destination(audio, tx, temporary) == AE_OK);
    address[0] = '\0';
    CHECK(ae_ctl_remove_net_destination(ctl, "tx", dest) == AE_OK);
    CHECK(ae_ctl_add_net_destination(ctl, "tx", dest) == AE_OK);
    CHECK(ae_ctl_clear_net_destinations(ctl, "tx") == AE_OK);

    CHECK(ae_ctl_play(NULL, "player", wav_path, 0, false, 1.0f) == AE_EPARAM);
    CHECK(ae_ctl_play(ctl, "player", NULL, 0, false, 1.0f) == AE_EPARAM);
    CHECK(ae_ctl_play(ctl, "player", "", 0, false, 1.0f) == AE_EPARAM);
    CHECK(ae_ctl_play(ctl, "player", wav_path, 0, false, -1.0f) == AE_EPARAM);
    CHECK(ae_ctl_play(ctl, "player", wav_path, 0, false, 1.0f) == AE_ESTATE);
    CHECK(ae_ctl_stop_play(NULL, "player", NULL) == AE_EPARAM);
    CHECK(ae_ctl_stop_play(ctl, "mix", NULL) == AE_ETYPE);

    CHECK(ae_start(audio) == AE_OK);
    CHECK(ae_ctl_play(ctl, "player", wav_path, -1, true, 0.5f) == AE_OK);
    CHECK(ae_ctl_play(ctl, "player", wav_path, 0, false, 1.0f) == AE_BUSY);
    CHECK(ae_ctl_stop_play(ctl, "player", wav_path) == AE_OK);
    CHECK(ae_ctl_play(ctl, "player", wav_path, -1, false, 1.0f) == AE_OK);
    CHECK(ae_ctl_stop_play(ctl, "player", NULL) == AE_OK);

    ae_ctl_disconnect(ctl);
    CHECK(!ae_ctl_connected(ctl));
    ae_ctl_destroy(ctl);
    ae_ctl_destroy(NULL);
    ae_destroy(audio);
    ctl = NULL;
    CHECK(ae_ctl_open(NULL, port, &ctl) == AE_IOFAILED && !ctl);
    return 0;
}
