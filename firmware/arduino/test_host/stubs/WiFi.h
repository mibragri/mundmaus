#pragma once
#include <Arduino.h>
#include <string>
// The raw TCP stream of a download: HTTPClient loads the body of a 200 response into it.
class WiFiClient {
 public:
  void load(const std::string& d) { data_ = d; pos_ = 0; }
  int available() { return (int)(data_.size() - pos_); }
  int readBytes(uint8_t* b, size_t n) {
    n = std::min(n, data_.size() - pos_);
    memcpy(b, data_.data() + pos_, n);
    pos_ += n;
    return (int)n;
  }
 private: std::string data_; size_t pos_ = 0;
};
