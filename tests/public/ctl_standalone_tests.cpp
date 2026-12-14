#include "aereborn_ctl.h"
#include "aereborn_ctl_cpp.h"

// Verifies that aereborn::ctl links and runs standalone without linking aereborn::aereborn.
int main()
{
    aereborn::ControlClient cpp_client;
    if (cpp_client.connected())
        return 1;
    if (cpp_client.set_gain("master", 1.0f) != aereborn::RetCode::ESTATE)
        return 2;
    if (cpp_client.connect(0) != aereborn::RetCode::EPARAM)
        return 3;
    if (cpp_client.play("player", "/tmp/a.wav") != aereborn::RetCode::ESTATE)
        return 8;
    if (cpp_client.stop_play("player") != aereborn::RetCode::ESTATE)
        return 9;

    ae_ctl *c_client = nullptr;
    if (ae_ctl_create(&c_client) != AE_OK || !c_client)
        return 4;
    if (ae_ctl_strerror(AE_ECONN) == nullptr)
    {
        ae_ctl_destroy(c_client);
        return 5;
    }
    if (ae_ctl_clear_net_destinations(c_client, "tx") != AE_ESTATE)
    {
        ae_ctl_destroy(c_client);
        return 6;
    }
    if (ae_ctl_set_imute(c_client, "mix", 1, true) != AE_ESTATE)
    {
        ae_ctl_destroy(c_client);
        return 7;
    }
    if (ae_ctl_play(c_client, "player", "/tmp/a.wav", 0, false, 1.0f) != AE_ESTATE ||
        ae_ctl_stop_play(c_client, "player", nullptr) != AE_ESTATE)
    {
        ae_ctl_destroy(c_client);
        return 10;
    }
    ae_ctl_destroy(c_client);
    return 0;
}
