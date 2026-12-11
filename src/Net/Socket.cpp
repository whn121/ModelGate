#include "Net/Socket.h"
#include "Logger/AsyncLogger.h"
#include <cerrno>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

Socket::Socket() = default;
Socket::~Socket()
{
    close();
}

bool Socket::m_init()
{
    close();
    fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ == -1)
    {
        LOG_ERROR("socket create failed: " + std::string(strerror(errno)));
        return false;
    }
    return true;
}

bool Socket::m_bind(uint16_t port, uint32_t addr_val)
{
    addr_.sin_family = AF_INET;
    addr_.sin_port = htons(port);
    addr_.sin_addr.s_addr = htonl(addr_val);
    return bind(fd_, (const sockaddr *)&addr_, sizeof(addr_)) >= 0;
}

bool Socket::m_listen(int backlog)
{
    return listen(fd_, backlog) >= 0;
}

void Socket::setReuseAddr(bool on)
{
    int opt = on ? 1 : 0;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
}

void Socket::close()
{
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
}