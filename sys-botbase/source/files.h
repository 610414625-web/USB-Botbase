#pragma once
#include <stdbool.h>

// SD card file commands (fileList / fileSize / fileRead / fileWrite / fileAppend /
// fileDelete / fileMkdir / fileRename) + transport-aware text reply helper.
// fileCommand() returns true when argv[0] was one of the file commands (the reply
// has already been sent on the active transport: USB frame or TCP stdout socket).
bool fileCommand(int argc, char** argv);

// Send a plain-text reply on the active transport (USB response frame or TCP stdout).
void botReply(const char* s);
