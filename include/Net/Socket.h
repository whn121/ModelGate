#pragma once

#include <cstdint>
#include <netinet/in.h>

// IPv4 TCP listener; Acceptor owns accept4 and libcurl owns upstream connections.
class Socket
{
  public:
    Socket();
    ~Socket();
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;

    bool m_init();
    bool m_bind(uint16_t port = 8080, uint32_t address = INADDR_ANY);
    bool m_listen(int backlog = 128);
    void setReuseAddr(bool on);
    int getFd() const
    {
        return fd_;
    }
    void close();

  private:
    int fd_ = -1;
    sockaddr_in addr_{};
};
