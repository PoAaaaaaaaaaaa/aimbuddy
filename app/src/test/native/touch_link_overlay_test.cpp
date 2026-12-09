#include "touch/touch_link.h"
#include "test_harness.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <optional>
#include <thread>

using namespace aimbuddy::touch;
using namespace aimbuddy::touch::protocol;

namespace {

/// A test-only loopback peer. It does not open input devices or hold the touchscreen.
class TestHelper {
public:
    ~TestHelper() {
        if (peer_ >= 0) ::close(peer_);
        if (listener_ >= 0) ::close(listener_);
    }

    bool connect(TouchLink& link) {
        listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listener_ < 0) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), size) < 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) < 0 ||
            ::listen(listener_, 1) < 0) return false;

        Reason reason = Reason::kUnreachable;
        std::thread client([&] { reason = link.connect(ntohs(address.sin_port), Token{2, 3}, 1000); });
        pollfd waiting{listener_, POLLIN, 0};
        bool ready = false;
        if (::poll(&waiting, 1, 1000) > 0) {
            peer_ = ::accept(listener_, nullptr, nullptr);
            if (peer_ >= 0) {
                timeval timeout{1, 0};
                int enable = 1;
                ::setsockopt(peer_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                ::setsockopt(peer_, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));
                RequestPacket login[2];
                ready = ::recv(peer_, login, sizeof(login), MSG_WAITALL) == static_cast<ssize_t>(sizeof(login)) &&
                        login[0].type == static_cast<uint8_t>(Request::kHello) && login[0].b == kVersion &&
                        login[1].type == static_cast<uint8_t>(Request::kToken) && send(makeReady(10, 100, 200));
            }
        }
        client.join();
        return ready && reason == Reason::kNone;
    }

    bool send(const ReportPacket& report) const {
        return ::send(peer_, &report, sizeof(report), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(report));
    }

    bool expectKeys() const {
        RequestPacket packet;
        return ::recv(peer_, &packet, sizeof(packet), MSG_WAITALL) == static_cast<ssize_t>(sizeof(packet)) &&
               packet.type == static_cast<uint8_t>(Request::kKeys);
    }

private:
    int listener_ = -1;
    int peer_ = -1;
};

std::optional<bool> nextOverlay(TouchLink& link) {
    for (int i = 0; i < 250; ++i) {
        if (const auto command = link.pollReports(); command.has_value()) return command;
        ::usleep(1000);
    }
    return std::nullopt;
}

}  // namespace

TEST(volume_overlay_up_is_delivered_even_first_and_on_a_second_press) {
    TestHelper helper;
    TouchLink link;
    if (!helper.connect(link)) { CHECK(false && "loopback connection"); return; }
    CHECK(!link.pollReports().has_value());
    CHECK(helper.send(makeOverlay(true)));
    CHECK(nextOverlay(link) == std::optional<bool>(true));
    CHECK(!link.pollReports().has_value());
    // The menu may have closed by a tap between the two presses.
    CHECK(helper.send(makeOverlay(true)));
    CHECK(nextOverlay(link) == std::optional<bool>(true));
}

TEST(volume_overlay_down_is_a_hide_command_not_no_command) {
    TestHelper helper;
    TouchLink link;
    if (!helper.connect(link)) { CHECK(false && "loopback connection"); return; }
    CHECK(helper.send(makeOverlay(false)));
    CHECK(nextOverlay(link) == std::optional<bool>(false));
    CHECK(!link.pollReports().has_value());
    CHECK(helper.send(makeOverlay(false)));
    CHECK(nextOverlay(link) == std::optional<bool>(false));
    CHECK(helper.send(makeOverlay(true)));
    CHECK(nextOverlay(link) == std::optional<bool>(true));
}

TEST(volume_overlay_reconnect_does_not_replay_the_previous_command) {
    TestHelper oldHelper;
    TestHelper newHelper;
    TouchLink link;
    if (!oldHelper.connect(link)) { CHECK(false && "old loopback connection"); return; }
    CHECK(oldHelper.send(makeOverlay(false)));
    CHECK(nextOverlay(link) == std::optional<bool>(false));
    if (!newHelper.connect(link)) { CHECK(false && "new loopback connection"); return; }
    CHECK(link.keys(true, 0));
    CHECK(newHelper.expectKeys());
    CHECK(!link.pollReports().has_value());
    CHECK(newHelper.send(makeOverlay(true)));
    CHECK(nextOverlay(link) == std::optional<bool>(true));
}
