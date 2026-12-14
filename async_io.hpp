#pragma once
#include <utility>
#include <boost/asio.hpp>
#include <aio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <filesystem>
#include <system_error>

namespace asio = boost::asio;
using asio::awaitable;
using asio::use_awaitable;

struct File {
    int fd;
    explicit File(const std::filesystem::path& path) {
        fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "Открытие файла");
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            ::close(fd);
            throw std::runtime_error("Журнал должен быть обычным файлом");
        }
    }
    File(const File&) = delete;
    ~File() { ::close(fd); }
};

inline awaitable<std::size_t> asyncRead(int fd, char* data, std::size_t size, off_t offset) {
    struct Request {
        aiocb control{};
        bool active = false;
        ~Request() {
            if (!active) return;
            const aiocb* list[] = {&control};
            while (aio_error(&control) == EINPROGRESS) aio_suspend(list, 1, nullptr);
            aio_return(&control);
        }
    } request;
    auto& control = request.control;
    control.aio_fildes = fd;
    control.aio_buf = data;
    control.aio_nbytes = size;
    control.aio_offset = offset;
    control.aio_sigevent.sigev_notify = SIGEV_NONE;
    asio::steady_timer timer(co_await asio::this_coro::executor);
    if (aio_read(&control) != 0)
        throw std::system_error(errno, std::generic_category(), "aio_read");
    request.active = true;
    int error;
    while ((error = aio_error(&control)) == EINPROGRESS) {
        timer.expires_after(std::chrono::milliseconds(1));
        co_await timer.async_wait(use_awaitable);
    }
    auto count = aio_return(&control);
    request.active = false;
    if (error != 0) throw std::system_error(error, std::generic_category(), "Чтение AIO");
    if (count < 0) throw std::system_error(errno, std::generic_category(), "aio_return");
    co_return std::size_t(count);
}
