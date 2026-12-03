#ifndef SCOPED_FD_H
#define SCOPED_FD_H

#include <unistd.h>

class ScopedFd {
public:
    explicit ScopedFd(int fd) : fd_(fd) {}
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;

    ~ScopedFd() { close(); }

    int get() const { return fd_; }

    int close()
    {
        if (fd_ < 0)
            return 0;

        const int fd = fd_;
        fd_ = -1;
        return ::close(fd);
    }

private:
    int fd_;
};

#endif
