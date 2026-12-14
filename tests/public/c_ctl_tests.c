#include "aereborn.h"
#include "aereborn_ctl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                             \
    do                                                                          \
    {                                                                           \
        if (!(cond))                                                            \
        {                                                                       \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                           \
        }                                                                       \
    } while (0)

int main(void)
{
    ae_center *audio = NULL;
    CHECK(ae_create(0, 10, &audio) == AE_OK && audio != NULL);
    const uint16_t port = ae_diag_port(audio);
    CHECK(port != 0);

    /* Conflicting fixed port logs an error and leaves the second server unavailable. */
    ae_center *conflict = NULL;
    CHECK(ae_create(port, 10, &conflict) == AE_OK && conflict != NULL);
    CHECK(ae_diag_port(conflict) == 0);
    ae_destroy(conflict);

    CHECK(ae_configure_network(audio, 0, "127.0.0.1", NULL) == AE_OK);
    ae_node mixer = 0, matrix = 0, tx = 0, rx = 0;
    const ae_map mono = {1, 1, NULL};
    CHECK(ae_create_mixer(audio, 48000, 1, 2, "mix", &mixer) == AE_OK);
    CHECK(ae_create_matrix(audio, 48000, mono, 1.0f, "master", &matrix) == AE_OK);
    CHECK(ae_create_onet(audio, 5, 48000, 1, AE_PCM, NULL, &tx) == AE_OK);
    CHECK(ae_create_inet(audio, 7, 48000, 1, NULL, &rx) == AE_OK);
    ae_node found = 0;
    CHECK(ae_find_node(audio, "master", &found) == AE_OK && found == matrix);
    CHECK(ae_find_node(audio, NULL, &found) == AE_EPARAM && found == matrix);
    CHECK(ae_create_mixer(audio, 48000, 1, 2, "master", &found) == AE_DUPLICATE && found == matrix);
    CHECK(ae_connect(audio, rx, mixer) == AE_OK);
    CHECK(ae_connect(audio, mixer, matrix) == AE_OK);
    CHECK(ae_connect(audio, matrix, tx) == AE_OK);
    CHECK(ae_commit(audio) == AE_OK);

    /* NULL and standalone helper checks. */
    CHECK(ae_ctl_create(NULL) == AE_EPARAM);
    CHECK(!ae_ctl_connected(NULL) && ae_ctl_port(NULL) == 0);
    CHECK(ae_ctl_connect(NULL, port, 0) == AE_EPARAM);
    CHECK(ae_ctl_set_gain(NULL, matrix, 0.5f) == AE_EPARAM);
    CHECK(ae_ctl_strerror(AE_OK) != NULL && ae_ctl_strerror(AE_ECONN) != NULL);
    CHECK(ae_node_make(0, 0) == 0);
    CHECK(ae_node_make(matrix >> 16, 0) == matrix);
    CHECK(ae_node_make(mixer >> 16, 1) == ae_port(mixer, 1));

    ae_ctl *ctl = NULL;
    CHECK(ae_ctl_create(&ctl) == AE_OK && ctl != NULL);
    CHECK(!ae_ctl_connected(ctl) && ae_ctl_port(ctl) == 0);
    CHECK(ae_ctl_set_gain(ctl, matrix, 0.5f) == AE_ESTATE);

    char err[128] = {0};
    CHECK(ae_ctl_last_error(ctl, err, sizeof(err)) > 0 && err[0] != '\0');
    CHECK(ae_ctl_connect(ctl, 0, 0) == AE_EPARAM);
    CHECK(ae_ctl_connect(ctl, port, 0) == AE_OK);
    CHECK(ae_ctl_connected(ctl) && ae_ctl_port(ctl) == port);
    CHECK(ae_ctl_last_error(ctl, err, sizeof(err)) == 0 && err[0] == '\0');

    found = 0;
    CHECK(ae_ctl_find_node(ctl, "master", &found) == AE_OK && found == matrix);
    CHECK(ae_ctl_find_node(ctl, "Master", &found) == AE_ENODE && found == matrix);
    CHECK(ae_ctl_find_node(ctl, NULL, &found) == AE_EPARAM && found == matrix);
    CHECK(ae_ctl_find_node(ctl, "master", NULL) == AE_EPARAM);
    CHECK(ae_ctl_set_gain(ctl, found, 0.5f) == AE_OK);
    CHECK(ae_ctl_set_gain(ctl, mixer, 0.5f) == AE_ETYPE);
    CHECK(ae_ctl_find_node(ctl, "mix", &found) == AE_OK && found == mixer);
    CHECK(ae_ctl_set_imute(ctl, ae_port(found, 1), true) == AE_OK);
    CHECK(ae_ctl_set_imute(ctl, ae_port(found, 1), false) == AE_OK);
    CHECK(ae_ctl_set_omute(ctl, ae_node_make(rx >> 16, 1), true) == AE_OK);
    CHECK(ae_ctl_set_omute(ctl, ae_node_make(rx >> 16, 1), false) == AE_OK);
    CHECK(ae_ctl_set_net_muted(ctl, rx, NULL, "10.0.0.1", 5, true) == AE_OK);
    CHECK(ae_ctl_set_net_muted(ctl, rx, "", "10.0.0.1", 5, false) == AE_OK);

    CHECK(ae_ctl_find_node(ctl, "absent", &found) == AE_ENODE);
    CHECK(ae_ctl_add_net_destination(ctl, tx, NULL, 19001, 7) == AE_EPARAM);
    CHECK(ae_ctl_last_error(ctl, err, sizeof(err)) > 0 && strstr(err, "destination") != NULL);
    CHECK(ae_ctl_add_net_destination(ctl, tx, "127.0.0.1", 19001, 7) == AE_OK);
    CHECK(ae_ctl_add_net_destination(ctl, tx, "127.0.0.1", 19001, 7) == AE_DUPLICATE);
    CHECK(ae_ctl_remove_net_destination(ctl, tx, "127.0.0.1", 19002, 7) == AE_ECONN);
    CHECK(ae_ctl_remove_net_destination(ctl, tx, "127.0.0.1", 19001, 7) == AE_OK);
    CHECK(ae_ctl_add_net_destination(ctl, tx, "127.0.0.1", 19003, 9) == AE_OK);
    CHECK(ae_ctl_clear_net_destinations(ctl, tx) == AE_OK);

    ae_ctl_disconnect(ctl);
    CHECK(!ae_ctl_connected(ctl) && ae_ctl_port(ctl) == 0);
    ae_ctl_destroy(ctl);
    ae_ctl_destroy(NULL);
    ae_destroy(audio);
    return 0;
}
