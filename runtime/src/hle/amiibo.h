// The GamePad's amiibo reader (nn_nfp.cpp): Settings > Controls > amiibo places a figure (a dump file).
// It stays on the reader until the game has read it (the amiibo rune searching), then is lifted.
#pragma once
#include <string>

namespace amiibo {

// read the dump and put the figure on the reader; false and `error` if the file isn't an amiibo
bool place(const std::string& path, std::string& error);
void lift();  // take it off without waiting

struct Status {
    bool library = false;    // the game has the amiibo library open
    bool searching = false;  // and is looking for a figure (the amiibo rune)
    bool placed = false;     // a figure is on the reader
    bool read = false;       // the game has read it (this placing)
    std::string file;        // the last figure placed (kept after it is lifted)
    std::string figure;      // its id and nickname, for the page
    std::string warning;     // e.g. a dump whose checksums don't match
};
Status status();

}  // namespace amiibo
