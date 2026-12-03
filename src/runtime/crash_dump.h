// --crash-dump FILE: when dt-port stops on a crash, hang or panic, it saves the guest's memory and its threads' registers
// as a PowerPC ELF core file, compressed with zstd. gdb-multiarch (with dt.elf), Ghidra, IDA and rizin open the
// decompressed core; src/tools/dtdump.py reads it directly and answers questions about the game's UE3 state.
#pragma once

#include "trace.h"

#include <string>
#include <vector>

namespace crash_dump
{
void SetPath(std::string path);
bool Enabled();
// Called by trace::Stop with every registered thread (`stopping` is the thread that stopped, if it runs guest code).
void Write(const char* reason, const std::vector<trace::ThreadState*>& threads, const trace::ThreadState* stopping);
} // namespace crash_dump
