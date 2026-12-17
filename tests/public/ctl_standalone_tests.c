#include "aereborn_ctl.h"

/* A client can use just the control header without creating a local audio engine. */
int main(void)
{
    ae_ctl *ctl = NULL;
    if (ae_ctl_create(&ctl) != AE_OK || !ctl)
        return 1;
    const bool ok = !ae_ctl_connected(ctl) && ae_strerror(AE_ECONN) &&
                    ae_ctl_connect(ctl, NULL, 0) == AE_EPARAM &&
                    ae_ctl_set_gain(ctl, "master", 1.0f) == AE_ESTATE &&
                    ae_ctl_clear_net_destinations(ctl, "tx") == AE_ESTATE &&
                    ae_ctl_set_imute(ctl, "mix", 1, true) == AE_ESTATE &&
                    ae_ctl_play(ctl, "player", "/tmp/a.wav", 0, false, 1.0f) == AE_ESTATE &&
                    ae_ctl_stop_play(ctl, "player", NULL) == AE_ESTATE;
    ae_ctl_destroy(ctl);
    return ok ? 0 : 2;
}
