#pragma once
// portal.h -- The portal page (dark theme, game buttons, update button)

#include <Arduino.h>
#include <array>

/// The portal page as a list of parts, almost all of them constants in flash, so that sending it
/// needs no block of heap in the size of the page.
class PortalPage {
public:
    /// Scans LittleFS /www/ for games. puffReady=false shows the pressure sensor warning.
    explicit PortalPage(bool puffReady);
    PortalPage(const PortalPage&) = delete;  // _parts points into _games
    PortalPage& operator=(const PortalPage&) = delete;

    /// False if the heap was too short for the list of games.
    bool complete() const { return _complete; }

    size_t length() const { return _length; }

    /// Copy up to maxLen bytes starting at offset. Returns the number copied, 0 at the end.
    size_t read(uint8_t* buf, size_t maxLen, size_t offset) const;

private:
    String _games;  // the game buttons
    std::array<const char*, 13> _parts{};
    size_t _length = 0;
    bool _complete = false;
};

/// Sent with status 503 when the page cannot be built. Reloads itself.
extern const char PORTAL_BUSY[];
extern const size_t PORTAL_BUSY_LEN;
