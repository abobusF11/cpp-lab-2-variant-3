#include "common.hpp"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <numbers>
#include <thread>
#include <vector>

struct Note {
    int midi;
    long long start, duration;
    double volume;
};

void writeNumber(std::ostream& out, std::uint32_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.put(char((value >> (8 * i)) & 255));
}

class Synthesizer {
    std::vector<Note> notes;
    std::vector<long long> sound;
    std::uint32_t rate;
    long long duration = 0;
    std::mutex mutex;

    std::size_t sampleIndex(long long milliseconds) const {
        return std::size_t(__int128(milliseconds) * rate / 1000);
    }

    void addNote(const Note& note, bool protect) {
        double frequency = 440.0 * std::pow(2.0, (note.midi - 69) / 12.0);
        auto begin = sampleIndex(note.start);
        auto end = sampleIndex(note.start + note.duration);
        for (auto i = begin; i < end; ++i) {
            double t = double(i - begin) / rate;
            long long value = std::llround(32767 * note.volume *
                std::sin(2 * std::numbers::pi * frequency * t));
            std::unique_lock<std::mutex> lock(mutex, std::defer_lock);
            if (protect) lock.lock();
            if ((value > 0 && sound[i] > LLONG_MAX - value) ||
                (value < 0 && sound[i] < LLONG_MIN - value))
                throw std::runtime_error("Переполнение звукового буфера");
            sound[i] += value;
        }
    }

public:
    Synthesizer(const std::string& path, std::uint32_t sampleRate) : rate(sampleRate) {
        std::ifstream input(path);
        if (!input) throw std::runtime_error("Не удалось открыть файл нот");
        std::string line;
        std::size_t lineNumber = 0;
        while (std::getline(input, line)) {
            ++lineNumber;
            if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
            std::istringstream row(line);
            Note note;
            if (!(row >> note.midi >> note.start >> note.duration >> note.volume)
                || note.midi < 0 || note.midi > 127 || note.start < 0 || note.duration < 0
                || !std::isfinite(note.volume) || note.volume < 0 || note.volume > 1
                || note.start > LLONG_MAX - note.duration)
                throw std::runtime_error("Некорректная нота в строке " + std::to_string(lineNumber));
            row >> std::ws;
            if (!row.eof()) throw std::runtime_error("Лишние данные в строке нот");
            duration = std::max(duration, note.start + note.duration);
            notes.push_back(note);
        }
        if (input.bad()) throw std::runtime_error("Ошибка чтения файла нот");

        __int128 count = __int128(duration) * rate / 1000;
        if (count > (std::numeric_limits<std::uint32_t>::max() - 36) / 2)
            throw std::runtime_error("Композиция слишком велика для обычного WAV");
        sound.assign(std::size_t(count), 0);
    }

    void calculate(int mode, int threadCount) {
        if (mode == 1) {
            for (const auto& note : notes) addNote(note, false);
            return;
        }
        threadCount = std::min<std::size_t>(threadCount, notes.size());
        std::vector<std::exception_ptr> errors(threadCount);
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < threadCount; ++i) {
                threads.emplace_back([&, i] {
                    try {
                        for (std::size_t j = i; j < notes.size(); j += threadCount)
                            addNote(notes[j], mode == 3);
                    } catch (...) { errors[i] = std::current_exception(); }
                });
            }
        }
        for (auto error : errors) if (error) std::rethrow_exception(error);
    }

    void save(const std::string& path) const {
        std::ofstream out(path, std::ios::binary);
        if (!out) throw std::runtime_error("Не удалось создать WAV");
        auto bytes = std::uint32_t(sound.size() * 2);
        out.write("RIFF", 4); writeNumber(out, 36 + bytes, 4);
        out.write("WAVEfmt ", 8); writeNumber(out, 16, 4);
        writeNumber(out, 1, 2);
        writeNumber(out, 1, 2);
        writeNumber(out, rate, 4); writeNumber(out, rate * 2, 4);
        writeNumber(out, 2, 2); writeNumber(out, 16, 2);
        out.write("data", 4); writeNumber(out, bytes, 4);
        std::uint64_t peak = 0;
        for (long long value : sound) {
            auto magnitude = value < 0 ? std::uint64_t(-(value + 1)) + 1 : std::uint64_t(value);
            peak = std::max(peak, magnitude);
            auto pcm = std::clamp(value, -32768LL, 32767LL);
            writeNumber(out, std::uint16_t(pcm), 2);
        }
        out.close();
        if (!out) throw std::runtime_error("Ошибка записи WAV");
        std::cout << "Нот: " << notes.size() << "\nДлительность: " << duration
                  << " мс\nОтсчётов: " << sound.size()
                  << "\nМаксимальная амплитуда до ограничения: " << peak << '\n';
    }
};

int main(int argc, char* argv[]) {
    Timer timer;
    try {
        if (argc != 6) {
            std::cerr << "Запуск: ./synth ноты.txt частота режим потоки результат.wav\n"
                      << "Режимы: 1 - последовательно, 2 - без защиты, 3 - с mutex\n";
            return 1;
        }
        auto rate = number(argv[2]), mode = number(argv[3]), threads = number(argv[4]);
        if (rate < 1 || rate > std::numeric_limits<std::uint32_t>::max() / 2
            || mode < 1 || mode > 3 || threads < 1 || threads > INT_MAX)
            throw std::runtime_error("Некорректная частота, режим или число потоков");
        namespace fs = std::filesystem;
        if (fs::weakly_canonical(argv[1]) == fs::weakly_canonical(argv[5])
            || (fs::exists(argv[5]) && fs::equivalent(argv[1], argv[5])))
            throw std::runtime_error("Выходной файл совпадает с файлом нот");
        if (mode == 2)
            std::cout << "Учебная гонка данных: правильность результата не гарантирована.\n";
        Synthesizer synth(argv[1], std::uint32_t(rate));
        synth.calculate(int(mode), int(threads));
        synth.save(argv[5]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
