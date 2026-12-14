#include "aereborn_ctl.h"
#include "aereborn_ctl_cpp.h"
#include <cstdio>

// Verifies that aereborn::ctl links and runs standalone without linking aereborn::aereborn.
int main()
{
    aereborn::ControlClient cpp_client;
    if (cpp_client.connected() || cpp_client.port() != 0)
        return 1;
    if (cpp_client.set_gain(aereborn::NodeId::make(1), 1.0f) != aereborn::RetCode::ESTATE)
        return 2;
    if (cpp_client.connect(0) != aereborn::RetCode::EPARAM)
        return 3;

    ae_ctl *c_client = nullptr;
    if (ae_ctl_create(&c_client) != AE_OK || !c_client)
        return 4;
    if (ae_ctl_strerror(AE_ECONN) == nullptr || ae_node_make(3, 1) != ((3ULL << 16) | 1ULL))
    {
        ae_ctl_destroy(c_client);
        return 5;
    }
    if (ae_ctl_clear_net_destinations(c_client, ae_node_make(1, 0)) != AE_ESTATE)
    {
        ae_ctl_destroy(c_client);
        return 6;
    }
    ae_node id = ae_node_make(3, 0);
    if (ae_ctl_find_node(c_client, "mix", &id) != AE_ESTATE ||
        ae_port(id, 1) != ae_node_make(3, 1) || ae_ctl_set_imute(c_client, ae_port(id, 1), true) != AE_ESTATE)
    {
        ae_ctl_destroy(c_client);
        return 7;
    }
    ae_ctl_destroy(c_client);
    return 0;
}
