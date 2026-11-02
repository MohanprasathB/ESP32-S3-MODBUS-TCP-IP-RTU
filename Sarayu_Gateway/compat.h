#ifndef COMPAT_H
#define COMPAT_H
// ─────────────────────────────────────────────────────────────────────────────
//  ESP8266 -> ESP32 compatibility shims
//  The ESP8266 LittleFS exposes `Dir dir = LittleFS.openDir(path); dir.next();
//  dir.fileName();`.  The ESP32 LittleFS uses File::openNextFile() instead.
//  This tiny wrapper lets modbus_handler.cpp keep its original loop shape.
// ─────────────────────────────────────────────────────────────────────────────
#include <Arduino.h>
#include <LittleFS.h>

class Dir {
public: v    
    Dir() {}
    explicit Dir(const char* path) { _dir = LittleFS.open(path); }

    bool next() {
        if (!_dir || !_dir.isDirectory()) return false;
        _cur = _dir.openNextFile();
        return (bool)_cur;
    }
    String fileName() { return _cur ? String(_cur.name()) : String(); }
    size_t fileSize() { return _cur ? _cur.size() : 0; }

private:
    File _dir;
    File _cur;
};

inline Dir openDirCompat(const char* path) { return Dir(path); }

#endif
