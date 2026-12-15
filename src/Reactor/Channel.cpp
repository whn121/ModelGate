#include "Reactor/Channel.h"
#include "Logger/AsyncLogger.h"

Channel::Channel(int fd) : fd_(fd) {}
Channel::~Channel() = default;

void Channel::handleEvent(uint32_t events)
{
    // A socket error or full hangup makes the connection unusable.
    if (events & (EPOLLERR | EPOLLHUP))
    {
        LOG_WARN("Channel error on fd=" + std::to_string(fd_) + " events=" + std::to_string(events));

        if (closecallback_)
            closecallback_();
        return;
    }

    // Read through the remaining input on an orderly write-side shutdown.
    if (events & EPOLLRDHUP)
    {
        events |= EPOLLIN;
    }

    if (events & EPOLLIN)
    {
        if (readcallback_)
        {
            readcallback_();
        }
    }

    if (events & EPOLLOUT)
    {
        if (writecallback_)
        {
            writecallback_();
        }
    }
}

void Channel::setEvents(uint32_t events)
{
    events_ = events;
}
uint32_t Channel::getEvents() const
{
    return events_;
}
void Channel::setreadCallBack(std::function<void()> cb)
{
    readcallback_ = cb;
}
void Channel::setwriteCallBack(std::function<void()> cb)
{
    writecallback_ = cb;
}
void Channel::setcloseCallBack(std::function<void()> cb)
{
    closecallback_ = cb;
}
void Channel::enableReading()
{
    events_ |= EPOLLIN;
}
void Channel::disableReading()
{
    events_ &= ~EPOLLIN;
} // 清理可读其他保留
void Channel::enableWriting()
{
    events_ |= EPOLLOUT;
}
void Channel::disableWriting()
{
    events_ &= ~EPOLLOUT;
}
