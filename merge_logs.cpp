#include "common.hpp"
#include "async_io.hpp"
#include <algorithm>
#include <deque>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

class ReadLimit {
    std::size_t maximum, active = 0;
    std::deque<std::shared_ptr<asio::steady_timer>> waiting;
public:
    explicit ReadLimit(std::size_t value) : maximum(value) {}
    awaitable<void> acquire() {
        if (active < maximum) { ++active; co_return; }
        auto timer = std::make_shared<asio::steady_timer>(co_await asio::this_coro::executor);
        timer->expires_at(asio::steady_timer::time_point::max());
        waiting.push_back(timer);
        boost::system::error_code error;
        co_await timer->async_wait(asio::redirect_error(use_awaitable, error));
    }
    void release() {
        if (waiting.empty()) { --active; return; }
        auto timer = waiting.front();
        waiting.pop_front();
        timer->cancel();
    }
};

struct Journal {
    std::ofstream out;
    std::size_t order = 0, failedFiles = 0;
    explicit Journal(const std::string& path) : out(path) {
        if (!out) throw std::runtime_error("Не удалось создать журнал чтений");
        out << "order\tfile_index\tevent\toffset\tbytes\tdetails\n";
    }
    void log(std::size_t file, const char* event, off_t offset,
             std::size_t bytes, const std::string& details = "OK") {
        out << ++order << '\t' << file + 1 << '\t' << event << '\t'
            << offset << '\t' << bytes << '\t' << std::quoted(details) << '\n';
        if (!out) throw std::runtime_error("Ошибка записи журнала чтений");
    }
};

struct Event {
    long long time;
    std::string message;
};

class LogReader {
    File file;
    asio::io_context& context;
    ReadLimit& limit;
    Journal& journal;
    std::size_t index;
    bool async, loading = false, ready = false, eof = false;
    std::vector<char> block, ahead;
    std::size_t position = 0, used = 0, aheadUsed = 0;
    off_t offset = 0;
    std::exception_ptr readError;
    asio::steady_timer changed;
    std::optional<long long> previous;

    awaitable<void> readAhead() {
        co_await limit.acquire();
        try {
            journal.log(index, "START", offset, 0);
            aheadUsed = co_await asyncRead(file.fd, ahead.data(), ahead.size(), offset);
            journal.log(index, "READ", offset, aheadUsed);
            offset += off_t(aheadUsed);
        } catch (...) {
            limit.release();
            journal.log(index, "READ_ERROR", offset, 0, "Ошибка асинхронного чтения");
            throw;
        }
        limit.release();
    }

    awaitable<std::size_t> readBlock() {
        if (!async) {
            ssize_t count;
            do { count = ::pread(file.fd, block.data(), block.size(), offset); }
            while (count < 0 && errno == EINTR);
            if (count < 0) throw std::system_error(errno, std::generic_category(), "pread");
            journal.log(index, "READ", offset, std::size_t(count));
            offset += count;
            co_return std::size_t(count);
        }
        startRead();
        while (!ready) {
            changed.expires_at(asio::steady_timer::time_point::max());
            boost::system::error_code error;
            co_await changed.async_wait(asio::redirect_error(use_awaitable, error));
        }
        if (readError) std::rethrow_exception(readError);
        block.swap(ahead);
        auto count = aheadUsed;
        ready = false;
        if (count > 0) startRead();
        co_return count;
    }

    Event parse(std::string line) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream row(line);
        std::string token, message;
        long long time;
        try {
            if (!(row >> token)) throw std::runtime_error("Пустая строка");
            time = number(token.c_str());
        } catch (const std::exception&) {
            throw std::runtime_error("Некорректная временная метка");
        }
        std::getline(row, message);
        if (!message.empty()) message.erase(0, 1);
        if (previous && time < *previous)
            throw std::runtime_error("Нарушен порядок меток во входном файле");
        previous = time;
        return {time, message};
    }

public:
    std::optional<Event> current;
    LogReader(const std::string& path, std::size_t fileIndex, std::size_t blockSize,
              bool asyncMode, asio::io_context& io, ReadLimit& readLimit, Journal& log)
        : file(path), context(io), limit(readLimit), journal(log), index(fileIndex),
          async(asyncMode), block(blockSize), ahead(asyncMode ? blockSize : 0), changed(io) {}

    void startRead() {
        if (!async || loading || ready || eof) return;
        loading = true;
        asio::co_spawn(context, readAhead(), [this](std::exception_ptr error) {
            readError = error;
            loading = false;
            ready = true;
            changed.cancel();
        });
    }

    awaitable<void> next() {
        current.reset();
        if (eof) co_return;
        try {
            std::string line;
            for (;;) {
                if (position == used) {
                    used = co_await readBlock();
                    position = 0;
                    if (used == 0) {
                        eof = true;
                        if (!line.empty()) current = parse(std::move(line));
                        co_return;
                    }
                }
                char ch = block[position++];
                if (ch == '\n') {
                    current = parse(std::move(line));
                    co_return;
                }
                line += ch;
            }
        } catch (const std::exception& error) {
            eof = true;
            ++journal.failedFiles;
            journal.log(index, "FILE_ERROR", offset, 0, error.what());
        }
    }
};

awaitable<void> merge(std::vector<std::unique_ptr<LogReader>>& readers,
                       std::ostream& out, std::size_t& records) {
    for (auto& reader : readers) reader->startRead();
    for (auto& reader : readers) co_await reader->next();
    for (;;) {
        LogReader* best = nullptr;
        for (auto& reader : readers)
            if (reader->current && (!best || reader->current->time < best->current->time))
                best = reader.get();
        if (!best) break;
        out << best->current->time << ' ' << best->current->message << '\n';
        if (!out) throw std::runtime_error("Ошибка записи общего журнала");
        ++records;
        co_await best->next();
    }
}

int main(int argc, char* argv[]) {
    Timer timer;
    try {
        if (argc < 7) {
            std::cerr << "Запуск: ./merge_logs sync|async блок лимит общий.txt чтения.tsv вход1.txt ...\n";
            return 1;
        }
        std::string mode = argv[1];
        auto block = number(argv[2]), maximum = number(argv[3]);
        if ((mode != "sync" && mode != "async") || block <= 0 || maximum <= 0)
            throw std::runtime_error("Нужны sync/async и положительные блок и лимит");
        namespace fs = std::filesystem;
        auto same = [](const fs::path& a, const fs::path& b) {
            return fs::weakly_canonical(a) == fs::weakly_canonical(b)
                || (fs::exists(a) && fs::exists(b) && fs::equivalent(a, b));
        };
        if (same(argv[4], argv[5])) throw std::runtime_error("Выход и журнал чтений должны различаться");
        for (int i = 6; i < argc; ++i)
            if (same(argv[i], argv[4]) || same(argv[i], argv[5]))
                throw std::runtime_error("Выходной файл совпадает с входным");
        asio::io_context context;
        ReadLimit limit{std::size_t(maximum)};
        Journal journal(argv[5]);
        std::ofstream output(argv[4]);
        if (!output) throw std::runtime_error("Не удалось создать общий журнал");
        std::vector<std::unique_ptr<LogReader>> readers;
        for (int i = 6; i < argc; ++i) {
            try {
                readers.push_back(std::make_unique<LogReader>(argv[i], i - 6,
                    std::size_t(block), mode == "async", context, limit, journal));
            } catch (const std::exception& error) {
                ++journal.failedFiles;
                journal.log(i - 6, "FILE_ERROR", 0, 0, std::string(argv[i]) + ": " + error.what());
            }
        }
        std::size_t records = 0;
        std::exception_ptr fatal;
        asio::co_spawn(context, merge(readers, output, records),
            [&](std::exception_ptr error) { fatal = error; });
        context.run();
        if (fatal) std::rethrow_exception(fatal);
        output.close(); journal.out.close();
        if (!output || !journal.out) throw std::runtime_error("Ошибка сохранения результатов");
        std::cout << "Записей: " << records << "\nФайлов с ошибками: " << journal.failedFiles << '\n';
        return journal.failedFiles == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
