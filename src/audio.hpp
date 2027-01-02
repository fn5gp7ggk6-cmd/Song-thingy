#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

constexpr int BANDS = 512;
constexpr int COLS_PER_SEC = 200;

struct Spectrogram {
    std::vector<uint8_t> data;       // BANDS values per column
    std::atomic<bool> ready{false};  // set once data is complete
};

std::shared_ptr<Spectrogram> analyze(std::vector<uint8_t> file);
