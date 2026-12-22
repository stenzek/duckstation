// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: PolyForm-Strict-1.0.0

#include "util/sockets.h"

#include "common/error.h"
#include "common/timer.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <string_view>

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

namespace {

std::atomic_bool s_async_connected{false};
std::atomic_bool s_async_disconnected{false};

class AsyncClientSocket final : public BufferedStreamSocket
{
public:
  using BufferedStreamSocket::BufferedStreamSocket;

protected:
  void OnConnected() override
  {
    DisableReadEvents();
    s_async_connected = true;
  }
  void OnDisconnected(const Error& error) override { s_async_disconnected = true; }
  void OnRead() override { ADD_FAILURE() << "Read events are disabled"; }
};

class GreetingServerSocket final : public BufferedStreamSocket
{
public:
  using BufferedStreamSocket::BufferedStreamSocket;

protected:
  void OnConnected() override
  {
    // The data should still be readable after the connection has been closed.
    Write("Hello", 5);
    Close();
  }
  void OnDisconnected(const Error& error) override {}
  void OnRead() override {}
};

} // namespace

TEST(Sockets, AsyncConnectAndDirectRead)
{
  s_async_connected = false;
  s_async_disconnected = false;

  Error error;
  const std::unique_ptr<SocketMultiplexer> multiplexer = SocketMultiplexer::Create(&error);
  ASSERT_TRUE(multiplexer) << error.GetDescription();

  const std::optional<SocketAddress> address =
    SocketAddress::Resolve(SocketAddress::Type::IPv4, "localhost", 0, &error);
  ASSERT_TRUE(address.has_value()) << error.GetDescription();
  const std::shared_ptr<ListenSocket> listener =
    multiplexer->CreateListenSocket<GreetingServerSocket>(address.value(), &error);
  ASSERT_TRUE(listener) << error.GetDescription();
  const std::shared_ptr<AsyncClientSocket> client =
    multiplexer->ConnectStreamSocketAsync<AsyncClientSocket>(*listener->GetLocalAddress(), &error);
  ASSERT_TRUE(client) << error.GetDescription();
  ASSERT_TRUE(WaitFor(s_async_connected));
  EXPECT_EQ(client->GetRemoteAddress().ToString(), listener->GetLocalAddress()->ToString());

  // The worker shouldn't touch the socket, even though it has been closed by the server.
  Timer::NanoSleep(50000000);
  EXPECT_FALSE(s_async_disconnected);

  char buffer[16];
  client->WaitForData(5000);
  ASSERT_EQ(client->StreamSocket::Read(buffer, sizeof(buffer)), 5u);
  EXPECT_EQ(std::string_view(buffer, 5), "Hello");
  EXPECT_TRUE(client->IsConnected());

  client->WaitForData(5000);
  client->CheckForDisconnect();
  EXPECT_FALSE(client->IsConnected());
  EXPECT_TRUE(s_async_disconnected);
}

TEST(Sockets, AsyncConnectFailureIsReported)
{
  s_async_connected = false;
  s_async_disconnected = false;

  Error error;
  const std::unique_ptr<SocketMultiplexer> multiplexer = SocketMultiplexer::Create(&error);
  ASSERT_TRUE(multiplexer) << error.GetDescription();

  // Get a port which nothing is listening on.
  const std::optional<SocketAddress> address = SocketAddress::Parse(SocketAddress::Type::IPv4, "127.0.0.1", 0, &error);
  ASSERT_TRUE(address.has_value()) << error.GetDescription();
  const std::shared_ptr<ListenSocket> listener =
    multiplexer->CreateListenSocket<GreetingServerSocket>(address.value(), &error);
  ASSERT_TRUE(listener) << error.GetDescription();
  const SocketAddress closed_address = *listener->GetLocalAddress();
  listener->Close();

  const std::shared_ptr<AsyncClientSocket> client =
    multiplexer->ConnectStreamSocketAsync<AsyncClientSocket>(closed_address, &error);
  if (client)
  {
    EXPECT_TRUE(WaitFor(s_async_disconnected));
    EXPECT_FALSE(client->IsConnected());
  }
  EXPECT_FALSE(s_async_connected);
}

TEST(Sockets, CloseListenerWithClients)
{
  Error error;
  const std::unique_ptr<SocketMultiplexer> multiplexer = SocketMultiplexer::Create(&error);
  ASSERT_TRUE(multiplexer) << error.GetDescription();

  const std::optional<SocketAddress> address = SocketAddress::Parse(SocketAddress::Type::IPv4, "127.0.0.1", 0, &error);
  ASSERT_TRUE(address.has_value()) << error.GetDescription();
  const std::shared_ptr<ListenSocket> listener = multiplexer->CreateListenSocket<ClientSocket>(address.value(), &error);
  const std::shared_ptr<ListenSocket> other_listener =
    multiplexer->CreateListenSocket<ClientSocket>(address.value(), &error);
  ASSERT_TRUE(listener && other_listener) << error.GetDescription();

  const std::shared_ptr<ClientSocket> client =
    multiplexer->ConnectStreamSocket<ClientSocket>(*listener->GetLocalAddress(), &error);
  const std::shared_ptr<ClientSocket> other_client =
    multiplexer->ConnectStreamSocket<ClientSocket>(*other_listener->GetLocalAddress(), &error);
  ASSERT_TRUE(client && other_client) << error.GetDescription();

  // Both ends of each connection.
  const Timer timer;
  while (multiplexer->GetClientSocketCount() < 4 && timer.GetTimeSeconds() < 5.0)
    Timer::NanoSleep(1000000);
  ASSERT_EQ(multiplexer->GetClientSocketCount(), 4u);

  // Sockets from the other listener should be left alone.
  listener->CloseWithClients();
  while (client->IsConnected() && timer.GetTimeSeconds() < 5.0)
    Timer::NanoSleep(1000000);
  EXPECT_FALSE(client->IsConnected());
  EXPECT_TRUE(other_client->IsConnected());

  other_client->Close();
  other_listener->CloseWithClients();
  EXPECT_FALSE(multiplexer->HasAnyOpenSockets());
}

TEST(Sockets, ReplacingListenerKeepsOthers)
{
  Error error;
  const std::unique_ptr<SocketMultiplexer> multiplexer = SocketMultiplexer::Create(&error);
  ASSERT_TRUE(multiplexer) << error.GetDescription();

  const std::optional<SocketAddress> address = SocketAddress::Parse(SocketAddress::Type::IPv4, "127.0.0.1", 0, &error);
  ASSERT_TRUE(address.has_value()) << error.GetDescription();
  std::shared_ptr<ListenSocket> listener = multiplexer->CreateListenSocket<ClientSocket>(address.value(), &error);
  const std::shared_ptr<ListenSocket> other_listener =
    multiplexer->CreateListenSocket<ClientSocket>(address.value(), &error);
  ASSERT_TRUE(listener && other_listener) << error.GetDescription();

  listener->Close();
  listener = multiplexer->CreateListenSocket<ClientSocket>(address.value(), &error);
  ASSERT_TRUE(listener) << error.GetDescription();

  const std::shared_ptr<ClientSocket> client =
    multiplexer->ConnectStreamSocket<ClientSocket>(*other_listener->GetLocalAddress(), &error);
  ASSERT_TRUE(client) << error.GetDescription();

  // Both ends of the connection.
  const Timer timer;
  while (multiplexer->GetClientSocketCount() < 2 && timer.GetTimeSeconds() < 5.0)
    Timer::NanoSleep(1000000);
  EXPECT_EQ(multiplexer->GetClientSocketCount(), 2u);
}
