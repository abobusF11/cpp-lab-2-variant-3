#pragma once
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

inline long long number(const char* text) {
    std::size_t end;
    long long value = std::stoll(text, &end);
    if (text[end] != '\0') throw std::runtime_error("Некорректное число");
    return value;
}

inline std::string timeNow() {
    auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    localtime_r(&now, &local);
    std::ostringstream text;
    text << std::put_time(&local, "%Y-%m-%d %H:%M:%S");
    return text.str();
}

struct Timer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    Timer() { std::cout << "Начало: " << timeNow() << '\n'; }
    ~Timer() {
        double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << "Конец: " << timeNow() << "\nВремя: " << ms << " мс\n";
    }
};
