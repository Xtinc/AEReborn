#include "device_monitor.h"
#include <algorithm>
#include <thread>
#include <utility>
#include <cstdint>
#include <unistd.h>
#include <cerrno>
#include "backend/alsa_backend.h"
#include <libudev.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>

using namespace aereborn;

namespace
{

template <class T, T *(*Release)(T *)> struct UdevDeleter
{
    void operator()(T *value) const noexcept { Release(value); }
};

template <class T, T *(*Release)(T *)>
using UdevPtr = std::unique_ptr<T, UdevDeleter<T, Release>>;

long card_number(udev_device *device) noexcept
{
    const auto *name = udev_device_get_sysname(device);
    if (!name || std::strncmp(name, "card", 4) != 0 || name[4] < '0' || name[4] > '9')
        return -1;
    char *end;
    const auto number = std::strtol(name + 4, &end, 10);
    return *end ? -1 : number;
}

using CardIds = std::map<std::string, std::string>;

std::string card_id(udev_device *device)
{
    const auto *card = udev_device_get_sysattr_value(device, "id");
    return card && *card ? std::string("hw:CARD=") + card + ",DEV=0" : std::string{};
}

bool is_usb_audio(udev_device *device) noexcept
{
    return udev_device_get_parent_with_subsystem_devtype(device, "usb", "usb_device") != nullptr;
}

const std::string *remember_card(CardIds &cards, udev_device *device, const char *path)
{
    auto id = card_id(device);
    if (id.empty())
        return nullptr;
    auto &cached = cards[path];
    cached = std::move(id);
    return &cached;
}

template <class Visit> void visit_cards(udev *context, Visit visit)
{
    UdevPtr<udev_enumerate, udev_enumerate_unref> list(udev_enumerate_new(context));
    if (!list || udev_enumerate_add_match_subsystem(list.get(), "sound") < 0 ||
        udev_enumerate_scan_devices(list.get()) < 0)
        return;

    udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(list.get()))
    {
        UdevPtr<udev_device, udev_device_unref> device(
            udev_device_new_from_syspath(context, udev_list_entry_get_name(entry)));
        if (device)
        {
            const auto number = card_number(device.get());
            if (number >= 0)
                visit(device.get(), number);
        }
    }
}

template <class Sink> void receive_card(udev_monitor *monitor, CardIds &cards, const Sink &sink)
{
    UdevPtr<udev_device, udev_device_unref> device(udev_monitor_receive_device(monitor));
    if (!device || card_number(device.get()) < 0)
        return;
    const auto *action = udev_device_get_action(device.get());
    const auto *path = udev_device_get_devpath(device.get());
    if (!action || !path)
        return;

    if (std::strcmp(action, "remove") == 0)
    {
        const auto card = cards.find(path);
        if (card == cards.end())
            return;
        auto id = std::move(card->second);
        cards.erase(card);
        sink({RawDeviceAction::Removed, RawDeviceDirection::Any, std::move(id)});
    }
    else
    {
        const auto added = std::strcmp(action, "add") == 0;
        if (!added && std::strcmp(action, "change") != 0)
            return;
        const auto update = added || cards.find(path) == cards.end() ? RawDeviceAction::Added : RawDeviceAction::Changed;
        if (const auto *id = remember_card(cards, device.get(), path))
            sink({update, RawDeviceDirection::Any, *id, is_usb_audio(device.get())});
    }
}

template <class Sink>
void listen_for_cards(udev *context, udev_monitor *monitor, int monitor_fd, int wake_fd, const Sink &sink) noexcept
{
    CardIds cards;
    try
    {
        visit_cards(context, [&](udev_device *device, long) {
            if (const auto *path = udev_device_get_devpath(device))
                remember_card(cards, device, path);
        });
    }
    catch (...)
    {
        // Keep listening if some existing cards could not be cached.
    }

    using Clock = std::chrono::steady_clock;
    constexpr std::chrono::milliseconds debounce_delay{200};
    struct Arrival
    {
        RawDeviceEvent event;
        Clock::time_point due;
    };
    // All arrivals use the same delay, so the front is always the next deadline.
    std::list<Arrival> pending;
    const auto on_card = [&](RawDeviceEvent event) {
        const auto entry = std::find_if(pending.begin(), pending.end(), [&](const Arrival &arrival) {
            return arrival.event.device_id == event.device_id;
        });
        if (event.action == RawDeviceAction::Removed)
        {
            if (entry != pending.end())
                pending.erase(entry);
            sink(std::move(event));
            return;
        }
        const auto due = Clock::now() + debounce_delay;
        if (entry == pending.end())
            pending.push_back({std::move(event), due});
        else
        {
            if (entry->event.action == RawDeviceAction::Added)
                event.action = RawDeviceAction::Added;
            *entry = {std::move(event), due};
            pending.splice(pending.end(), pending, entry);
        }
    };

    pollfd fds[] = {{wake_fd, POLLIN, 0}, {monitor_fd, POLLIN, 0}};
    for (;;)
    {
        int timeout = -1;
        if (!pending.empty())
        {
            const auto remaining = pending.front().due - Clock::now();
            const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
            timeout = remaining <= Clock::duration::zero() ? 0 : static_cast<int>(millis.count()) + 1;
        }
        if (::poll(fds, 2, timeout) < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents || (fds[1].revents & (POLLHUP | POLLNVAL)))
            break;
        try
        {
            if (fds[1].revents & (POLLIN | POLLERR))
                receive_card(monitor, cards, on_card);
            while (!pending.empty() && pending.front().due <= Clock::now())
            {
                auto event = std::move(pending.front().event);
                pending.pop_front();
                const auto directions = AlsaBackend::probe_directions(event.device_id);
                if (!directions.capture && !directions.playback)
                    continue;
                if (directions.capture != directions.playback)
                    event.direction = directions.capture ? RawDeviceDirection::Capture : RawDeviceDirection::Playback;
                sink(std::move(event));
            }
        }
        catch (...)
        {
            // An event may be dropped if its data or command cannot be allocated.
        }
    }
}

} // namespace

std::vector<std::string> DeviceMonitor::enumerate_usb(bool capture)
{
    const UdevPtr<udev, udev_unref> context(udev_new());
    if (!context)
        return {};

    std::vector<std::pair<long, std::string>> cards;
    visit_cards(context.get(), [&](udev_device *device, long number) {
        if (!is_usb_audio(device))
            return;
        auto id = card_id(device);
        if (id.empty())
            return;
        const auto directions = AlsaBackend::probe_directions(id, {capture, !capture});
        if (capture ? directions.capture : directions.playback)
            cards.emplace_back(number, std::move(id));
    });
    std::sort(cards.rbegin(), cards.rend());

    std::vector<std::string> ids;
    ids.reserve(cards.size());
    for (auto &card : cards)
        ids.push_back(std::move(card.second));
    return ids;
}

struct DeviceMonitor::Subscription
{
    ~Subscription()
    {
        if (worker.joinable())
        {
            const std::uint64_t wake = 1;
            while (::write(wake_fd, &wake, sizeof(wake)) < 0 && errno == EINTR)
            {
            }
            worker.join();
        }
        if (wake_fd >= 0)
            ::close(wake_fd);
    }

    UdevPtr<udev, udev_unref> context{udev_new()};
    UdevPtr<udev_monitor, udev_monitor_unref> monitor;
    int wake_fd = -1;
    std::thread worker;
};

DeviceMonitor::DeviceMonitor() = default;

DeviceMonitor::~DeviceMonitor()
{
    subscription_.reset();
    log_stopped();
}

bool DeviceMonitor::subscribe()
{
    auto subscription = std::make_unique<Subscription>();
    if (!subscription->context)
        return false;
    auto &monitor = subscription->monitor;
    monitor.reset(udev_monitor_new_from_netlink(subscription->context.get(), "udev"));
    if (!monitor || udev_monitor_filter_add_match_subsystem_devtype(monitor.get(), "sound", nullptr) < 0 ||
        udev_monitor_enable_receiving(monitor.get()) < 0)
        return false;

    const auto monitor_fd = udev_monitor_get_fd(monitor.get());
    if (monitor_fd < 0)
        return false;
    subscription->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (subscription->wake_fd < 0)
        return false;

    subscription->worker = std::thread([this, state = subscription.get(), monitor_fd] {
        listen_for_cards(state->context.get(), state->monitor.get(), monitor_fd, state->wake_fd,
                         [this](RawDeviceEvent event) { dispatch(std::move(event)); });
    });
    subscription_ = std::move(subscription);
    return true;
}
