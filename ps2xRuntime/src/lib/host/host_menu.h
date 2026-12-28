#pragma once

#include <string>

class PS2Runtime;

namespace ps2host
{
    void drawMenu(PS2Runtime &runtime, bool &open, std::string &message, bool fillViewport = false);
}
