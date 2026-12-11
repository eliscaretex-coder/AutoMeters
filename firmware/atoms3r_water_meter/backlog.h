// =============================================================================
//  Backlog: readings waiting to be sent, kept in flash (LittleFS)
//
//  A first-in first-out list of records (bytes). Every reading goes in here
//  first and is taken out only after Supabase has stored it, so readings taken
//  while the Internet is down (or the Atom restarts) are never lost and are
//  sent in the order they were taken.
//
//  Files /bl/<n>.q, each up to SEG_MAX bytes; a record = 0xA5, length (2
//  bytes), data. The read position (file + offset) is kept in Preferences
//  ("bl"). When the space runs out the oldest file is dropped (its readings
//  are lost, but the meters' totals are cumulative, so the water is still
//  counted at the next reading that gets through).
//
//  Without a LittleFS partition (Atom built with another partition scheme)
//  the list lives in RAM only: RAM_MAX records, lost at a restart.
//
//  Used by one task only (the sender task): no locking inside.
// =============================================================================
#pragma once
#include <Arduino.h>
#include <FS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <deque>
#include <string>
#include <functional>

class Backlog {
public:
  static const uint32_t SEG_MAX = 32 * 1024;
  static const uint16_t REC_MAX = 2048;
  static const uint8_t REC_MAGIC = 0xA5;
  static const size_t RAM_MAX = 120;

  // Position after the records handed out by peek(): give it back to commit().
  struct Pos { uint32_t seg; uint32_t off; uint32_t bytes; int n; };

  bool begin(size_t maxBytes) {
    maxBytes_ = maxBytes;
    if (!LittleFS.begin(true)) {
      Serial.println("Backlog: no LittleFS partition, keeping readings in RAM only");
      fs_ = false;
      return false;
    }
    fs_ = true;
    if (!LittleFS.exists("/bl")) LittleFS.mkdir("/bl");
    // Which files are there
    uint32_t lo = 0, hi = 0;
    File dir = LittleFS.open("/bl");
    if (dir) {
      for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        const char *nm = f.name();
        const char *s = strrchr(nm, '/');
        uint32_t n = strtoul(s ? s + 1 : nm, nullptr, 10);
        f.close();
        if (!n) continue;
        if (!lo || n < lo) lo = n;
        if (n > hi) hi = n;
      }
      dir.close();
    }
    Preferences p;
    p.begin("bl", true);
    uint32_t pSeg = p.getULong("seg", 0), pOff = p.getULong("off", 0);
    p.end();
    if (!lo) {                       // nothing stored
      first_ = last_ = pSeg ? pSeg + 1 : 1;
      off_ = 0;
    } else if (pSeg > hi) {          // everything was sent
      for (uint32_t s = lo; s <= hi; s++) LittleFS.remove(segName(s));
      first_ = last_ = pSeg + 1;
      off_ = 0;
    } else {
      for (uint32_t s = lo; s < pSeg; s++) LittleFS.remove(segName(s));  // sent already
      first_ = pSeg >= lo ? pSeg : lo;
      off_ = pSeg >= lo ? pOff : 0;
      last_ = hi;
    }
    savePos();
    // Count what is waiting
    count_ = 0;
    bytes_ = 0;
    bool badTail = false;
    for (uint32_t s = first_; s <= last_; s++) {
      uint32_t o = s == first_ ? off_ : 0;
      File f = LittleFS.open(segName(s), "r");
      if (!f) continue;
      size_t size = f.size();
      if (s == last_) lastSize_ = size;
      if (o) f.seek(o);
      while (o + 3 <= size) {
        uint8_t h[3];
        if (f.read(h, 3) != 3) break;
        uint16_t len = h[1] | (h[2] << 8);
        if (h[0] != REC_MAGIC || !len || len > REC_MAX || o + 3 + len > size) { if (s == last_) badTail = true; break; }
        f.seek(o + 3 + len);
        o += 3 + len;
        count_++;
        bytes_ += 3 + len;
      }
      f.close();
    }
    if (badTail) { last_++; lastSize_ = 0; }  // a write cut by a power loss: carry on in a new file
    Serial.printf("Backlog: %lu reading(s) waiting in flash (%lu bytes)\n", (unsigned long)count_, (unsigned long)bytes_);
    return true;
  }

  // Add a record at the end. False = no room.
  bool push(const uint8_t *data, size_t len) {
    if (!len || len > REC_MAX) return false;
    if (!fs_) {
      while (ram_.size() >= RAM_MAX) { ram_.pop_front(); dropped_++; }
      ram_.emplace_back((const char *)data, len);
      count_ = ram_.size();
      return true;
    }
    // Room: drop the oldest file while the list is too big or the flash too full
    while ((bytes_ + 3 + len > maxBytes_ || LittleFS.totalBytes() - LittleFS.usedBytes() < 3 + len + 16 * 1024) && first_ < last_)
      dropOldest();
    if (lastSize_ + 3 + len > SEG_MAX && lastSize_ > 0) { last_++; lastSize_ = 0; }
    File f = LittleFS.open(segName(last_), "a");
    if (!f) return false;
    uint8_t h[3] = {REC_MAGIC, (uint8_t)(len & 0xFF), (uint8_t)(len >> 8)};
    uint8_t buf[3 + REC_MAX];
    memcpy(buf, h, 3);
    memcpy(buf + 3, data, len);
    size_t w = f.write(buf, 3 + len);  // one write: a power loss leaves a short tail, found at start-up
    f.close();
    if (w != 3 + len) { last_++; lastSize_ = 0; return false; }
    lastSize_ += 3 + len;
    bytes_ += 3 + len;
    count_++;
    return true;
  }

  // Hand out up to maxN records (at most maxBytes in all) from the front, oldest
  // first, without removing them. cb returns false to stop. Returns how many.
  int peek(int maxN, size_t maxBytes, const std::function<bool(const uint8_t *, size_t)> &cb, Pos &after) {
    after = {first_, off_, 0, 0};
    if (!count_) return 0;
    if (!fs_) {
      for (size_t i = 0; i < ram_.size() && after.n < maxN; i++) {
        if (after.n && after.bytes + ram_[i].size() > maxBytes) break;
        if (!cb((const uint8_t *)ram_[i].data(), ram_[i].size())) break;
        after.bytes += ram_[i].size();
        after.n++;
      }
      return after.n;
    }
    static uint8_t buf[REC_MAX];
    uint32_t s = first_, o = off_;
    while (after.n < maxN && s <= last_) {
      File f = LittleFS.open(segName(s), "r");
      size_t size = f ? f.size() : 0;
      if (f && o) f.seek(o);
      while (after.n < maxN && f && o + 3 <= size) {
        uint8_t h[3];
        if (f.read(h, 3) != 3) break;
        uint16_t len = h[1] | (h[2] << 8);
        if (h[0] != REC_MAGIC || !len || len > REC_MAX || o + 3 + len > size) { o = size; break; }  // damaged: skip the rest
        if (after.n && after.bytes + 3 + len > maxBytes) { f.close(); return after.n; }
        if (f.read(buf, len) != len) { o = size; break; }
        if (!cb(buf, len)) { f.close(); return after.n; }
        o += 3 + len;
        after.bytes += 3 + len;
        after.n++;
        after.seg = s;
        after.off = o;
      }
      if (f) f.close();
      if (after.n >= maxN) break;
      if (s == last_) break;
      // end of this file: the next one starts at 0
      s++;
      o = 0;
      after.seg = s;
      after.off = 0;
    }
    return after.n;
  }

  // Remove what peek() handed out (Supabase has it now)
  void commit(const Pos &after) {
    if (!after.n) return;
    if (!fs_) {
      for (int i = 0; i < after.n && !ram_.empty(); i++) ram_.pop_front();
      count_ = ram_.size();
      return;
    }
    for (uint32_t s = first_; s < after.seg; s++) LittleFS.remove(segName(s));
    first_ = after.seg;
    off_ = after.off;
    count_ = count_ > (uint32_t)after.n ? count_ - after.n : 0;
    bytes_ = bytes_ > after.bytes ? bytes_ - after.bytes : 0;
    if (!count_) {  // all sent: start clean
      for (uint32_t s = first_; s <= last_; s++) LittleFS.remove(segName(s));
      first_ = last_ = last_ + 1;
      off_ = 0;
      lastSize_ = 0;
      bytes_ = 0;
    }
    savePos();
  }

  uint32_t count() const { return count_; }
  uint32_t dropped() const { return dropped_; }
  bool inFlash() const { return fs_; }
  // 0..1: how full the list is
  float fill() const {
    if (!fs_) return (float)ram_.size() / RAM_MAX;
    return maxBytes_ ? (float)bytes_ / maxBytes_ : 0;
  }

private:
  bool fs_ = false;
  size_t maxBytes_ = 0;
  uint32_t first_ = 1, last_ = 1, off_ = 0, lastSize_ = 0;
  volatile uint32_t count_ = 0;
  uint32_t bytes_ = 0;
  volatile uint32_t dropped_ = 0;
  std::deque<std::string> ram_;

  static String segName(uint32_t s) {
    char b[20];
    snprintf(b, sizeof b, "/bl/%08lu.q", (unsigned long)s);
    return String(b);
  }

  void savePos() {
    Preferences p;
    p.begin("bl", false);
    p.putULong("seg", first_);
    p.putULong("off", off_);
    p.end();
  }

  // The oldest file goes (no room): count what it still held
  void dropOldest() {
    File f = LittleFS.open(segName(first_), "r");
    uint32_t n = 0, b = 0;
    if (f) {
      size_t size = f.size();
      uint32_t o = off_;
      if (o) f.seek(o);
      while (o + 3 <= size) {
        uint8_t h[3];
        if (f.read(h, 3) != 3) break;
        uint16_t len = h[1] | (h[2] << 8);
        if (h[0] != REC_MAGIC || !len || len > REC_MAX || o + 3 + len > size) break;
        f.seek(o + 3 + len);
        o += 3 + len;
        n++;
        b += 3 + len;
      }
      f.close();
    }
    LittleFS.remove(segName(first_));
    first_++;
    off_ = 0;
    count_ = count_ > n ? count_ - n : 0;
    bytes_ = bytes_ > b ? bytes_ - b : 0;
    dropped_ += n;
    savePos();
    Serial.printf("Backlog full: %lu oldest reading(s) dropped\n", (unsigned long)n);
  }
};
