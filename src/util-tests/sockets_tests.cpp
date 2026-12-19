// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "util/sockets.h"

#include "common/error.h"
#include "common/timer.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>

#ifdef _WIN32
#include "common/windows_headers.h"
#include <WinSock2.h>
#endif

namespace {

std::atomic_bool s_server_received{false};
std::atomic_bool s_server_disconnected{false};

class ServerSocket final : public BufferedStreamSocket
{
public:
  using BufferedStreamSocket::BufferedStreamSocket;

protected:
  void OnConnected() override {}
  void OnDisconnected(const Error& error) override { s_server_disconnected = true; }

  void OnRead() override
  {
    ReleaseReadBuffer(AcquireReadBuffer().size());

    // Leave a stale error behind, like an earlier call that would have blocked.
#ifdef _WIN32
    WSASetLastError(WSAEWOULDBLOCK);
#else
    errno = EAGAIN;
#endif
    s_server_received = true;
  }
};

class ClientSocket final : public BufferedStreamSocket
{
public:
  using BufferedStreamSocket::BufferedStreamSocket;

protected:
  void OnConnected() override {}
  void OnDisconnected(const Error& error) override {}
  void OnRead() override {}
};

bool WaitFor(const std::atomic_bool& flag)
{
  const Timer timer;
  while (!flag && timer.GetTimeSeconds() < 5.0)
    Timer::NanoSleep(1000000);
  return flag;
}

} // namespace

TEST(Sockets, DisconnectIsSeenAfterStaleError)
{
  Error error;
  const std::unique_ptr<SocketMultiplexer> multiplexer = SocketMultiplexer::Create(&error);
  ASSERT_TRUE(multiplexer) << error.GetDescription();

  const std::optional<SocketAddress> address = SocketAddress::Parse(SocketAddress::Type::IPv4, "127.0.0.1", 0, &error);
  ASSERT_TRUE(address.has_value()) << error.GetDescription();
  const std::shared_ptr<ListenSocket> listener = multiplexer->CreateListenSocket<ServerSocket>(address.value(), &error);
  ASSERT_TRUE(listener) << error.GetDescription();
  const std::shared_ptr<ClientSocket> client =
    multiplexer->ConnectStreamSocket<ClientSocket>(*listener->GetLocalAddress(), &error);
  ASSERT_TRUE(client) << error.GetDescription();

  const u8 value = 0;
  ASSERT_EQ(client->Write(&value, sizeof(value)), sizeof(value));
  ASSERT_TRUE(WaitFor(s_server_received));

  client->Close();
  EXPECT_TRUE(WaitFor(s_server_disconnected));
}
