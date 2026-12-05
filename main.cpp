#define _CRT_SECURE_NO_WARNINGS
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <random>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <algorithm>
#include <filesystem>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace std;

// how long one cpu tick lasts in real time (milliseconds)
const int TICK_MS = 100;

// how often the backing store file can be written, in real time (milliseconds)
const int BACKING_WRITE_MS = 100;

// console color codes
const string RESET = "\033[0m";
const string RED = "\033[91m";
const string GREEN = "\033[92m";
const string YELLOW = "\033[93m";
const string CYAN = "\033[96m";
const string GRAY = "\033[90m";
const string WHITE = "\033[97m";

const string DIVIDER = "------------------------------------------";

const string DEVELOPERS = "Justin David, Kryster Limpin, Railey Singson";
const string LAST_UPDATED = "12-05-2026";

// where the pages that are not in main memory are saved
const string BACKING_FILE = "csopesy-backing-store.txt";

// every process starts with a 64 byte symbol table segment for its variables
const int SYMBOL_TABLE_BYTES = 64;
const int MAX_VARIABLES = 32;

// every memory size in the specs is a power of 2 from 2^6 to 2^16 bytes
const long long MIN_PROCESS_MEM = 64;
const long long MAX_PROCESS_MEM = 65536;

// the main memory is a real array inside the emulator, so it is kept to 16 MB at most
const long long MAX_MAIN_MEM = 16777216;

// Settings loaded from config.txt
struct Config {
    int numCpu = 4;
    string scheduler = "rr";
    long long quantum = 5;
    long long batchFreq = 1;
    long long minIns = 50;
    long long maxIns = 100;
    long long delay = 0;

    // memory settings
    long long maxOverallMem = 16384;
    long long memPerFrame = 256;
    long long minMemPerProc = 256;
    long long maxMemPerProc = 4096;
};

// One instruction that a process can run
struct Instruction {
    string type;               // PRINT, DECLARE, ADD, SUBTRACT, SLEEP or FOR
    vector<string> args;       // the operands of the instruction
    vector<Instruction> body;  // only used by FOR
    int repeats = 0;           // only used by FOR
};

// One slot of the main memory. pid is -1 when the frame is free.
struct Frame {
    int pid = -1;
    int page = -1;
};

// One entry of the page table of a process
struct PageEntry {
    int frame = -1;      // frame number, only used when the page is valid
    bool valid = false;  // valid-invalid bit, invalid means the page is in the backing store
    bool dirty = false;  // modify bit, set when the page is written to while in a frame
};

// A process and everything it needs while running
struct Process {
    string name;
    int id = 0;
    string createdAt;
    string finishedAt;
    vector<Instruction> code;  // FOR loops are already unrolled here
    int pc = 0;                // the current instruction line
    vector<string> logs;       // output of PRINT
    int core = -1;             // -1 means it's not on a core
    bool finished = false;
    bool crashed = false;      // shut down because of a memory access violation
    string crashTime;          // HH:MM:SS of the violation
    string crashAddr;          // the address that caused it
    long long wakeTick = 0;  // tick when a sleeping process can run again
    long long delayLeft = 0; // busy waiting ticks before the next instruction

    // memory of this process
    long long memSize = 0;      // bytes the process asked for
    int pageCount = 0;          // memSize / mem-per-frame, rounded up
    vector<PageEntry> pageTable;  // one entry per page
    map<string, int> vars;      // variable name -> slot in the symbol table
};

Config config;
mutex mtx;                    // guards everything below
vector<Process*> processes;   // every process ever made
map<int, Process*> byId;      // id -> process, for the memory manager
deque<Process*> readyQueue;
vector<Process*> sleeping;
vector<Process*> cores;       // what each core is running, nullptr if idle
vector<long long> coreTicks;  // how long the current process has been on each core
long long cpuTicks = 0;
bool generating = false;
long long batchTicks = 0;     // ticks since the last dummy process was made
int nextId = 1;
int nextBatchNum = 1;

// the main memory and the backing store
vector<uint8_t> physical;                   // every frame, one after the other
vector<Frame> frames;                       // says which page each frame holds
deque<int> freeFrames;                      // free-frame list, used as a queue
deque<int> loadOrder;                       // used frames in the order they were loaded, for FIFO
map<string, vector<uint8_t>> backingStore;  // pages saved in csopesy-backing-store.txt
bool backingStoreChanged = false;           // the file gets written again at the end of the tick
long long pagesIn = 0;
long long pagesOut = 0;

// cpu tick counters for vmstat
long long idleTicks = 0;
long long activeTicks = 0;

atomic<bool> running(true);
bool initialized = false;
thread schedulerThread;
mt19937 rng((unsigned)time(nullptr));

// Returns a random number from lo to hi
long long randRange(long long lo, long long hi) {
    uniform_int_distribution<long long> dist(lo, hi);
    return dist(rng);
}

// Returns the current time like 01/18/2024 09:15:22AM
string timestamp() {
    time_t now = time(nullptr);
    char buf[32];
    strftime(buf, sizeof(buf), "%m/%d/%Y %I:%M:%S%p", localtime(&now));
    return buf;
}

// Keeps a value inside the uint16 range
uint16_t clamp16(long long value) {
    if (value < 0) return 0;
    if (value > 65535) return 65535;
    return (uint16_t)value;
}

// Wraps text in a color, or leaves it plain if colors are off
string paint(const string& text, const string& color, bool useColor = true) {
    if (!useColor) return text;
    return color + text + RESET;
}

// Adds spaces to the end of text until it's the given width
string padRight(string text, size_t width) {
    if (text.size() < width) text += string(width - text.size(), ' ');
    return text;
}

// Turns one byte into two hex digits
string hexByte(uint8_t b) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%02x", b);
    return buf;
}

// Turns a number into a 0x hex address, like 0x500
string hexAddr(int addr) {
    stringstream ss;
    ss << "0x" << uppercase << hex << addr;
    return ss.str();
}

// Turns 0x500 into 500. Only accepts the hex form used by READ and WRITE
bool parseAddr(const string& s, int& out) {
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    char* end = nullptr;
    long value = strtol(s.c_str() + 2, &end, 16);
    if (end == s.c_str() + 2 || *end != '\0') return false;
    if (value < 0 || value > 0xFFFF) return false;
    out = (int)value;
    return true;
}

// Removes the spaces at the start and the end of a string
string trim(const string& s) {
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == string::npos) return "";
    size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// Makes a copy of a string in uppercase
string upper(string s) {
    for (char& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

// Splits a string on spaces
vector<string> splitWords(const string& s) {
    vector<string> words;
    stringstream ss(s);
    string word;
    while (ss >> word) words.push_back(word);
    return words;
}

// Checks that a word can be used as a variable name
bool isVarName(const string& s) {
    if (s.empty()) return false;
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') return false;
    for (char c : s)
        if (!isalnum((unsigned char)c) && c != '_') return false;
    return true;
}

// Checks that a word is a plain positive number
bool isNumber(const string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (!isdigit((unsigned char)c)) return false;
    return true;
}

// Numbers bigger than this are capped. Every setting and value we use is far below it
// (the biggest is 2^32 in config.txt, uint16 values get clamped to 65535 anyway)
const long long NUMBER_CAP = 1000000000000LL;

// Turns a string of digits into a number, false if it isn't a plain positive number.
// stoll would crash the program on anything past 9223372036854775807, so we cap instead
bool toNumber(const string& s, long long& out) {
    if (!isNumber(s)) return false;
    out = 0;
    for (char c : s) {
        out = out * 10 + (c - '0');
        if (out > NUMBER_CAP) {
            out = NUMBER_CAP;
            break;
        }
    }
    return true;
}

// Same as toNumber but for strings already checked to be numbers
long long numberOf(const string& s) {
    long long value = 0;
    toNumber(s, value);
    return value;
}

// Turns on color support in the Windows console
void enableColors() {
#ifdef _WIN32
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    GetConsoleMode(out, &mode);
    SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
}

// Prints the main prompt
void printPrompt() {
    cout << paint("root:\\>", GREEN) << " ";
}

// Clears the console
void clearScreen() {
#ifdef _WIN32
    system("cls");
#else
    system("clear");
#endif
}

// Prints the CSOPESY banner
void printHeader() {
    cout << CYAN << R"ART(
  ____ ____   ___  ____  _____ ______   __
 / ___/ ___| / _ \|  _ \| ____/ ___\ \ / /
| |   \___ \| | | | |_) |  _| \___ \\ V /
| |___ ___) | |_| |  __/| |___ ___) || |
 \____|____/ \___/|_|   |_____|____/ |_|
)ART" << RESET;
    cout << paint(DIVIDER, GRAY) << "\n";
    cout << paint("Welcome to CSOPESY Emulator!", WHITE) << "\n\n";
    cout << "Developers:\n" << DEVELOPERS << "\n\n";
    cout << "Last updated: " << paint(LAST_UPDATED, YELLOW) << "\n";
    cout << paint(DIVIDER, GRAY) << "\n\n";
}

// Checks that a number is a power of 2 (1, 2, 4, 8, ...)
bool isPowerOf2(long long n) {
    return n >= 1 && (n & (n - 1)) == 0;
}

// Process memory sizes must be a power of 2 between 64 bytes and 65536 bytes
bool validMemSize(long long size) {
    if (size < MIN_PROCESS_MEM || size > MAX_PROCESS_MEM) return false;
    return isPowerOf2(size);
}

// Prints a note when a value from config.txt had to be changed
void configNote(const string& msg) {
    cout << paint("Note: " + msg, YELLOW) << "\n";
}

// Reads config.txt, returns false if the file is missing
bool loadConfig() {
    ifstream file("config.txt");
    if (!file) return false;

    string key, value;
    while (file >> key >> value) {
        // take off the quotes around values like "rr"
        if (value.size() >= 2 && value.front() == '"') value = value.substr(1, value.size() - 2);

        if (key == "scheduler") {
            config.scheduler = value;
            continue;
        }

        // every other setting is a number, a bad value keeps the default
        long long num = 0;
        if (!toNumber(value, num)) continue;

        if (key == "num-cpu") config.numCpu = (int)min(num, 128LL);
        else if (key == "quantum-cycles") config.quantum = num;
        else if (key == "batch-process-freq") config.batchFreq = num;
        else if (key == "min-ins") config.minIns = num;
        else if (key == "max-ins") config.maxIns = num;
        else if (key == "delay-per-exec" || key == "delays-per-exec") config.delay = num;
        else if (key == "max-overall-mem") config.maxOverallMem = num;
        else if (key == "mem-per-frame") config.memPerFrame = num;
        else if (key == "min-mem-per-proc") config.minMemPerProc = num;
        else if (key == "max-mem-per-proc") config.maxMemPerProc = num;
    }

    // keep the values in their allowed ranges
    if (config.numCpu < 1) config.numCpu = 1;
    if (config.numCpu > 128) config.numCpu = 128;
    if (config.quantum < 1) config.quantum = 1;
    if (config.batchFreq < 1) config.batchFreq = 1;
    if (config.minIns < 1) config.minIns = 1;
    if (config.maxIns < config.minIns) config.maxIns = config.minIns;
    if (config.delay < 0) config.delay = 0;

    // Memory values have to be powers of 2. The specs say 64 to 65536 bytes, but the quiz
    // also uses smaller ones (like mem-per-frame 8), so any power of 2 is accepted and only
    // the values that can't work are changed. A note is printed for every change.
    // main memory
    if (!isPowerOf2(config.maxOverallMem)) {
        configNote("max-overall-mem " + to_string(config.maxOverallMem) + " is not a power of 2, using 16384");
        config.maxOverallMem = 16384;
    } else if (config.maxOverallMem > MAX_MAIN_MEM) {
        configNote("max-overall-mem " + to_string(config.maxOverallMem) + " is too big, using " + to_string(MAX_MAIN_MEM));
        config.maxOverallMem = MAX_MAIN_MEM;
    }

    // frame size, it can't be bigger than the whole memory
    if (!isPowerOf2(config.memPerFrame)) {
        configNote("mem-per-frame " + to_string(config.memPerFrame) + " is not a power of 2, using 256");
        config.memPerFrame = 256;
    }
    if (config.memPerFrame > config.maxOverallMem) {
        configNote("mem-per-frame " + to_string(config.memPerFrame) + " is bigger than max-overall-mem, using " +
                   to_string(config.maxOverallMem));
        config.memPerFrame = config.maxOverallMem;
    }

    // process memory, from 64 bytes (room for the symbol table) up to 65536 bytes
    long long* procMem[2] = {&config.minMemPerProc, &config.maxMemPerProc};
    const string procKey[2] = {"min-mem-per-proc", "max-mem-per-proc"};
    const long long procDefault[2] = {256, 4096};
    for (int i = 0; i < 2; i++) {
        long long& mem = *procMem[i];
        if (!isPowerOf2(mem)) {
            configNote(procKey[i] + " " + to_string(mem) + " is not a power of 2, using " + to_string(procDefault[i]));
            mem = procDefault[i];
        } else if (mem < MIN_PROCESS_MEM) {
            configNote(procKey[i] + " " + to_string(mem) + " raised to " + to_string(MIN_PROCESS_MEM) +
                       ", a process needs 64 bytes for its symbol table");
            mem = MIN_PROCESS_MEM;
        } else if (mem > MAX_PROCESS_MEM) {
            configNote(procKey[i] + " " + to_string(mem) + " lowered to " + to_string(MAX_PROCESS_MEM) +
                       ", the largest process size in the specs");
            mem = MAX_PROCESS_MEM;
        }
    }
    if (config.maxMemPerProc < config.minMemPerProc) {
        configNote("max-mem-per-proc is smaller than min-mem-per-proc, using " + to_string(config.minMemPerProc));
        config.maxMemPerProc = config.minMemPerProc;
    }
    return true;
}

// Finds a process by name, nullptr if it doesn't exist
Process* findProcess(const string& name) {
    for (Process* p : processes)
        if (p->name == name) return p;
    return nullptr;
}

// Name of one page inside the backing store
string pageKey(Process* p, int page) {
    return p->name + ":page" + to_string(page);
}

// Builds the text of csopesy-backing-store.txt from the pages in the backing store
string backingStoreText() {
    stringstream out;
    out << "csopesy backing store\n";
    out << "page size: " << config.memPerFrame << " bytes\n";
    out << "pages: " << backingStore.size() << "\n";
    // go through the processes in the order they were made, and their pages in order,
    // so the file reads p01:page0, p01:page1, ... instead of alphabetical order
    for (Process* p : processes) {
        if (p->finished) continue;  // its pages were already taken out of the backing store
        for (int i = 0; i < p->pageCount; i++) {
            map<string, vector<uint8_t>>::iterator it = backingStore.find(pageKey(p, i));
            if (it == backingStore.end()) continue;
            out << it->first << " |";
            // a page with nothing written to it is shortened so the file stays small
            bool allZeros = true;
            for (uint8_t b : it->second)
                if (b != 0) allZeros = false;
            if (allZeros) {
                out << " all zeros\n";
                continue;
            }
            for (uint8_t b : it->second) out << " " << hexByte(b);
            out << "\n";
        }
    }
    return out.str();
}

// Writes the backing store text to csopesy-backing-store.txt
void writeBackingStore(const string& text) {
    ofstream out(BACKING_FILE);
    out << text;
}

// Finds the frame a page is in, -1 if the page is not in memory
int residentFrame(Process* p, int page) {
    if (page < 0 || page >= p->pageCount) return -1;
    if (!p->pageTable[page].valid) return -1;
    return p->pageTable[page].frame;
}

// Gets a frame for a new page. Takes the first one in the free-frame list, and if
// there is none, the page that has been in memory the longest is the victim (FIFO)
int pickFrame() {
    if (!freeFrames.empty()) {
        int f = freeFrames.front();
        freeFrames.pop_front();
        return f;
    }

    int victim = loadOrder.front();
    loadOrder.pop_front();

    Process* owner = byId[frames[victim].pid];
    if (owner != nullptr) {
        PageEntry& entry = owner->pageTable[frames[victim].page];
        // a clean page is already the same in the backing store, so only a dirty one is written back
        if (entry.dirty) {
            vector<uint8_t> bytes(physical.begin() + victim * config.memPerFrame,
                                  physical.begin() + (victim + 1) * config.memPerFrame);
            backingStore[pageKey(owner, frames[victim].page)] = bytes;
            backingStoreChanged = true;
        }
        entry.valid = false;
        entry.dirty = false;
        entry.frame = -1;
    }
    frames[victim].pid = -1;
    frames[victim].page = -1;
    pagesOut++;
    return victim;
}

// Page fault: brings a page from the backing store into a frame
int pageFault(Process* p, int page) {
    int f = pickFrame();
    vector<uint8_t>::iterator start = physical.begin() + f * config.memPerFrame;

    // bring the page from the backing store into the frame
    vector<uint8_t>& bytes = backingStore[pageKey(p, page)];
    bytes.resize(config.memPerFrame, 0);
    copy(bytes.begin(), bytes.end(), start);
    frames[f].pid = p->id;
    frames[f].page = page;
    loadOrder.push_back(f);

    // update the page table, the page is valid now
    p->pageTable[page].frame = f;
    p->pageTable[page].valid = true;
    p->pageTable[page].dirty = false;
    pagesIn++;
    return f;
}

// Reads one byte from the memory of a process, false if the address is invalid
bool memRead(Process* p, int addr, uint8_t& out) {
    if (addr < 0 || addr >= p->memSize) return false;
    int page = addr / (int)config.memPerFrame;    // page number
    int offset = addr % (int)config.memPerFrame;  // offset inside the page
    int f = residentFrame(p, page);
    if (f < 0) f = pageFault(p, page);
    out = physical[f * config.memPerFrame + offset];
    return true;
}

// Writes one byte to the memory of a process, false if the address is invalid
bool memWrite(Process* p, int addr, uint8_t value) {
    if (addr < 0 || addr >= p->memSize) return false;
    int page = addr / (int)config.memPerFrame;    // page number
    int offset = addr % (int)config.memPerFrame;  // offset inside the page
    int f = residentFrame(p, page);
    if (f < 0) f = pageFault(p, page);
    physical[f * config.memPerFrame + offset] = value;
    p->pageTable[page].dirty = true;
    return true;
}

// Reads a uint16 (two bytes, low byte first) from the memory of a process
bool memRead16(Process* p, int addr, uint16_t& out) {
    uint8_t lo = 0, hi = 0;
    if (!memRead(p, addr, lo)) return false;
    if (!memRead(p, addr + 1, hi)) return false;
    out = (uint16_t)(lo | (hi << 8));
    return true;
}

// Writes a uint16 (two bytes, low byte first) to the memory of a process
bool memWrite16(Process* p, int addr, uint16_t value) {
    if (!memWrite(p, addr, (uint8_t)(value & 0xFF))) return false;
    return memWrite(p, addr + 1, (uint8_t)(value >> 8));
}

// Gives the frames and the backing store pages of a process back to the system
void freeProcessMemory(Process* p) {
    for (int i = 0; i < p->pageCount; i++) {
        PageEntry& entry = p->pageTable[i];
        if (!entry.valid) continue;
        int f = entry.frame;
        frames[f].pid = -1;
        frames[f].page = -1;
        // the frame goes to the end of the free-frame list
        freeFrames.push_back(f);
        loadOrder.erase(find(loadOrder.begin(), loadOrder.end(), f));
        entry.valid = false;
        entry.frame = -1;
    }
    for (int i = 0; i < p->pageCount; i++)
        if (backingStore.erase(pageKey(p, i)) > 0) backingStoreChanged = true;
}

// Finds the slot of a variable, or takes the next free one
int varSlot(Process* p, const string& name) {
    map<string, int>::iterator it = p->vars.find(name);
    if (it != p->vars.end()) return it->second;
    // the symbol table only has room for 32 variables
    if ((int)p->vars.size() >= MAX_VARIABLES) return -1;
    int slot = (int)p->vars.size();
    p->vars[name] = slot;
    return slot;
}

// Gives a variable a new value. Variables live in the symbol table of the process
bool setVar(Process* p, const string& name, long long value) {
    int slot = varSlot(p, name);
    if (slot < 0) return true;  // no more room, the declaration is ignored
    return memWrite16(p, slot * 2, clamp16(value));
}

// Reads a variable, 0 if it was not declared yet
bool getVar(Process* p, const string& name, long long& out) {
    int slot = varSlot(p, name);
    if (slot < 0) { out = 0; return true; }
    uint16_t value = 0;
    if (!memRead16(p, slot * 2, value)) return false;
    out = value;
    return true;
}

// Reads a variable or a plain number
bool readOperand(Process* p, const string& s, long long& out) {
    if (!s.empty() && isdigit((unsigned char)s[0])) {
        out = numberOf(s);
        return true;
    }
    return getVar(p, s, out);
}

// Rolls a memory size for a new dummy process
long long randMemSize() {
    int steps = 0;
    for (long long m = config.minMemPerProc; m <= config.maxMemPerProc; m *= 2) steps++;
    return config.minMemPerProc * (1LL << randRange(0, steps - 1));
}

// Picks an even address inside the data area of a process
int randDataAddr(long long memSize) {
    long long low = SYMBOL_TABLE_BYTES;
    long long high = memSize - 2;
    long long steps = (high - low) / 2;
    return (int)(low + 2 * randRange(0, steps));
}

// Makes a random instruction, FOR loops can nest up to 3 deep
Instruction randomInstruction(const string& procName, int depth, long long memSize) {
    const string varNames[] = {"x", "y", "z"};
    Instruction ins;

    // READ and WRITE need room after the 64 byte symbol table
    bool hasData = memSize > SYMBOL_TABLE_BYTES + 2;

    // only allow FOR if we haven't hit the nesting limit yet. 0-4 are the MO1 instructions,
    // 5-6 are READ and WRITE (only when there is room for them) and 7 is FOR
    vector<int> picks = {0, 1, 2, 3, 4};
    if (hasData) {
        picks.push_back(5);
        picks.push_back(6);
    }
    if (depth < 3) picks.push_back(7);
    int pick = picks[randRange(0, (long long)picks.size() - 1)];

    if (pick == 0) {
        ins.type = "PRINT";
        ins.args = {"Hello world from " + procName + "!"};
    } else if (pick == 1) {
        ins.type = "DECLARE";
        ins.args = {varNames[randRange(0, 2)], to_string(randRange(0, 100))};
    } else if (pick == 2 || pick == 3) {
        ins.type = (pick == 2) ? "ADD" : "SUBTRACT";
        // second operand is a variable, third one is a plain number
        ins.args = {varNames[randRange(0, 2)], varNames[randRange(0, 2)], to_string(randRange(0, 100))};
    } else if (pick == 4) {
        ins.type = "SLEEP";
        ins.args = {to_string(randRange(1, 5))};
    } else if (pick == 5) {
        ins.type = "READ";
        ins.args = {varNames[randRange(0, 2)], hexAddr(randDataAddr(memSize))};
    } else if (pick == 6) {
        ins.type = "WRITE";
        ins.args = {hexAddr(randDataAddr(memSize)), varNames[randRange(0, 2)]};
    } else {
        ins.type = "FOR";
        ins.repeats = (int)randRange(1, 3);
        int bodySize = (int)randRange(1, 3);
        for (int i = 0; i < bodySize; i++)
            ins.body.push_back(randomInstruction(procName, depth + 1, memSize));
    }
    return ins;
}

// Unrolls FOR loops into a flat list so the cpu can run them one at a time
void flatten(const Instruction& ins, vector<Instruction>& out) {
    if (ins.type == "FOR") {
        for (int r = 0; r < ins.repeats; r++)
            for (const Instruction& inner : ins.body) flatten(inner, out);
    } else {
        out.push_back(ins);
    }
}

// Makes the process and gives it its memory. The pages all start in the backing store
Process* newProcess(const string& name, long long memSize) {
    Process* p = new Process();
    p->name = name;
    p->id = nextId++;
    p->createdAt = timestamp();

    p->memSize = memSize;
    // round up so a process smaller than a frame still gets one page
    // (the unused part of that page is internal fragmentation)
    p->pageCount = (int)((memSize + config.memPerFrame - 1) / config.memPerFrame);
    // every page starts invalid, nothing is loaded until the process touches it (demand paging).
    // all the pages start in the backing store, so a page fault always brings the page from there
    p->pageTable.assign(p->pageCount, PageEntry());
    for (int i = 0; i < p->pageCount; i++)
        backingStore[pageKey(p, i)] = vector<uint8_t>(config.memPerFrame, 0);
    backingStoreChanged = true;

    processes.push_back(p);
    byId[p->id] = p;
    return p;
}

// Creates a process with random instructions and puts it in the ready queue
Process* createProcess(const string& name, long long memSize) {
    Process* p = newProcess(name, memSize);

    // keep adding random instructions until we reach the target count
    long long count = randRange(config.minIns, config.maxIns);
    while ((long long)p->code.size() < count)
        flatten(randomInstruction(name, 0, memSize), p->code);
    p->code.resize((size_t)count);  // cut off extra lines from the last loop

    readyQueue.push_back(p);
    return p;
}

// Creates a process that runs the instructions typed by the user
Process* createUserProcess(const string& name, long long memSize, const vector<Instruction>& code) {
    Process* p = newProcess(name, memSize);
    p->code = code;
    readyQueue.push_back(p);
    return p;
}

// Gives the next free name like p01, p02 and so on
string nextBatchName() {
    while (true) {
        stringstream ss;
        ss << "p" << setw(2) << setfill('0') << nextBatchNum++;
        if (findProcess(ss.str()) == nullptr) return ss.str();
    }
}

// Shuts a process down when it reads or writes memory that is not its own
void crashProcess(Process* p, int addr) {
    time_t now = time(nullptr);
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", localtime(&now));

    p->crashed = true;
    p->finished = true;
    p->finishedAt = timestamp();
    p->crashTime = buf;
    p->crashAddr = hexAddr(addr);
    freeProcessMemory(p);
}

// Runs the current instruction of a process on the given core
void execute(Process* p, int coreId) {
    Instruction& ins = p->code[p->pc];

    if (ins.type == "PRINT") {
        string msg = ins.args[0];
        // tack on the variable's value if one was given
        if (ins.args.size() > 1 && !ins.args[1].empty()) {
            long long value = 0;
            getVar(p, ins.args[1], value);
            msg += to_string(value);
        }
        p->logs.push_back(paint("(" + timestamp() + ")", GRAY) + " " +
                          paint("Core:" + to_string(coreId), CYAN) + " \"" + msg + "\"");
    } else if (ins.type == "DECLARE") {
        setVar(p, ins.args[0], numberOf(ins.args[1]));
    } else if (ins.type == "ADD" || ins.type == "SUBTRACT") {
        long long a = 0, b = 0;
        readOperand(p, ins.args[1], a);
        readOperand(p, ins.args[2], b);
        setVar(p, ins.args[0], ins.type == "ADD" ? a + b : a - b);
    } else if (ins.type == "SLEEP") {
        p->wakeTick = cpuTicks + numberOf(ins.args[0]);
    } else if (ins.type == "READ") {
        // takes the value at the address and puts it in the variable
        int addr = 0;
        uint16_t value = 0;
        parseAddr(ins.args[1], addr);
        if (!memRead16(p, addr, value)) {
            crashProcess(p, addr);
            return;
        }
        setVar(p, ins.args[0], value);
    } else if (ins.type == "WRITE") {
        // puts the value of the variable, or the number, at the address
        int addr = 0;
        long long value = 0;
        parseAddr(ins.args[0], addr);
        readOperand(p, ins.args[1], value);
        if (!memWrite16(p, addr, clamp16(value))) {
            crashProcess(p, addr);
            return;
        }
    }

    p->pc++;
}

// Parses one instruction written by the user, false if it is not valid
bool parseInstruction(const string& text, Instruction& ins) {
    string s = trim(text);
    string op;
    size_t i = 0;
    while (i < s.size() && s[i] != ' ' && s[i] != '(') op += s[i++];
    op = upper(op);
    string rest = trim(s.substr(i));

    if (op == "PRINT") {
        // PRINT("text"), PRINT(var) or PRINT("text" + var)
        if (!rest.empty() && rest[0] == '(') {
            if (rest.back() != ')') return false;
            rest = rest.substr(1, rest.size() - 2);
        }
        vector<string> pieces;
        string piece;
        bool inString = false;
        for (char c : rest) {
            if (c == '"') { inString = !inString; piece += c; }
            else if (c == '+' && !inString) { pieces.push_back(trim(piece)); piece.clear(); }
            else piece += c;
        }
        pieces.push_back(trim(piece));

        string msg, var;
        for (const string& part : pieces) {
            if (part.empty()) continue;
            if (part[0] == '"') {
                if (part.size() < 2 || part.back() != '"') return false;
                msg += part.substr(1, part.size() - 2);
            } else if (isVarName(part)) {
                if (!var.empty()) return false;  // only one variable per PRINT
                var = part;
            } else {
                return false;
            }
        }
        ins.type = "PRINT";
        ins.args = {msg, var};
        return true;
    }

    vector<string> tok = splitWords(rest);
    int addr = 0;

    if (op == "DECLARE") {
        if (tok.size() != 2 || !isVarName(tok[0]) || !isNumber(tok[1])) return false;
        ins.type = op;
        ins.args = tok;
        return true;
    }
    if (op == "ADD" || op == "SUBTRACT") {
        if (tok.size() != 3 || !isVarName(tok[0])) return false;
        if (!isVarName(tok[1]) && !isNumber(tok[1])) return false;
        if (!isVarName(tok[2]) && !isNumber(tok[2])) return false;
        ins.type = op;
        ins.args = tok;
        return true;
    }
    if (op == "SLEEP") {
        if (tok.size() != 1 || !isNumber(tok[0])) return false;
        ins.type = op;
        ins.args = tok;
        return true;
    }
    if (op == "READ") {
        if (tok.size() != 2 || !isVarName(tok[0]) || !parseAddr(tok[1], addr)) return false;
        ins.type = op;
        ins.args = tok;
        return true;
    }
    if (op == "WRITE") {
        if (tok.size() != 2 || !parseAddr(tok[0], addr)) return false;
        if (!isVarName(tok[1]) && !isNumber(tok[1])) return false;
        ins.type = op;
        ins.args = tok;
        return true;
    }
    return false;
}

// Splits the instruction string of screen -c on semicolons and parses each one
bool parseInstructions(const string& text, vector<Instruction>& out) {
    // some test cases copy the instructions with \" still in them
    string clean;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '"') continue;
        clean += text[i];
    }

    vector<string> parts;
    string part;
    bool inString = false;
    for (char c : clean) {
        if (c == '"') { inString = !inString; part += c; }
        else if (c == ';' && !inString) { parts.push_back(part); part.clear(); }
        else part += c;
    }
    parts.push_back(part);

    for (const string& p : parts) {
        if (trim(p).empty()) continue;  // empty part from a trailing semicolon
        Instruction ins;
        if (!parseInstruction(p, ins)) return false;
        out.push_back(ins);
    }
    return out.size() >= 1 && out.size() <= 50;
}

// Takes a process off its core
void removeFromCore(int c) {
    cores[c]->core = -1;
    cores[c] = nullptr;
}

// Frees the memory of a process that is done
void finishProcess(Process* p) {
    p->finished = true;
    p->finishedAt = timestamp();
    freeProcessMemory(p);
}

// Memory is given to a process when it is assigned a CPU worker. A process that needs more
// frames than the whole main memory has can never be given its memory, so it can never run
bool fitsInMemory(Process* p) {
    return p->pageCount <= (int)frames.size();
}

// Gives every idle core the first process in the ready queue that can be given memory.
// The ones that can never fit stay in the ready queue and wait forever
void fillIdleCores() {
    for (int c = 0; c < config.numCpu; c++) {
        if (cores[c] != nullptr) continue;
        for (deque<Process*>::iterator it = readyQueue.begin(); it != readyQueue.end(); ++it) {
            if (!fitsInMemory(*it)) continue;
            cores[c] = *it;
            readyQueue.erase(it);
            cores[c]->core = c;
            coreTicks[c] = 0;
            break;
        }
    }
}

// Background loop that ticks the cpu and runs the processes on each core
void schedulerLoop() {
    chrono::steady_clock::time_point nextTick = chrono::steady_clock::now();
    chrono::steady_clock::time_point lastBackingWrite = nextTick;
    while (running) {
        string backingText;  // filled in when the backing store file needs to be written
        bool writeBacking = false;
        {
            lock_guard<mutex> lock(mtx);

            // move processes that are done sleeping back to the ready queue
            for (size_t i = 0; i < sleeping.size();) {
                if (sleeping[i]->wakeTick <= cpuTicks) {
                    readyQueue.push_back(sleeping[i]);
                    sleeping.erase(sleeping.begin() + i);
                } else {
                    i++;
                }
            }

            // idle cores grab the next processes in line
            fillIdleCores();

            int busy = 0;  // cores that had a process to run this tick
            for (int c = 0; c < config.numCpu; c++) {
                Process* p = cores[c];
                if (p == nullptr) continue;
                busy++;
                coreTicks[c]++;

                // busy waiting, the process keeps the core but does nothing
                if (p->delayLeft > 0) {
                    p->delayLeft--;
                } else {
                    execute(p, c);
                    p->delayLeft = config.delay;
                }

                if (p->crashed) {
                    // the memory manager already took its memory back
                    removeFromCore(c);
                } else if (p->pc >= (int)p->code.size()) {
                    // no more instructions left
                    finishProcess(p);
                    removeFromCore(c);
                } else if (p->wakeTick > cpuTicks) {
                    // it just went to sleep so it gives up the core
                    sleeping.push_back(p);
                    removeFromCore(c);
                } else if (config.scheduler == "rr" && coreTicks[c] >= config.quantum) {
                    // time slice is used up, back of the line
                    readyQueue.push_back(p);
                    removeFromCore(c);
                }
            }

            // count the cores that worked and the ones that sat idle. This uses the count from
            // before the finished, sleeping and preempted processes were taken off their cores,
            // because those cores still ran an instruction this tick
            activeTicks += busy;
            idleTicks += config.numCpu - busy;

            // make a new dummy process at the end of every batch-process-freq ticks, counted
            // from when scheduler-start was typed. With a big batch-process-freq the cpu sits
            // idle until the first one is made
            if (generating) {
                batchTicks++;
                if (batchTicks >= config.batchFreq) {
                    createProcess(nextBatchName(), randMemSize());
                    batchTicks = 0;
                }
            }

            // refill right away so cores don't sit empty until the next tick
            fillIdleCores();

            cpuTicks++;

            // the backing store file is written at most once every BACKING_WRITE_MS of real
            // time instead of after every page out, and only if the backing store changed.
            // Writing it every tick would slow the ticks down when there are a lot of pages
            chrono::steady_clock::time_point now = chrono::steady_clock::now();
            if (backingStoreChanged && now - lastBackingWrite >= chrono::milliseconds(BACKING_WRITE_MS)) {
                backingText = backingStoreText();
                backingStoreChanged = false;
                writeBacking = true;
                lastBackingWrite = now;
            }
        }

        // writing the file happens after letting go of the lock, so the commands typed
        // in the main menu don't have to wait for it
        if (writeBacking) writeBackingStore(backingText);

        // wait for the start of the next tick. The time spent doing the tick counts toward
        // the TICK_MS, so the ticks stay on schedule even when there is a lot of work
        nextTick += chrono::milliseconds(TICK_MS);
        chrono::steady_clock::time_point now = chrono::steady_clock::now();
        if (nextTick < now) nextTick = now;  // fell behind, don't rush to catch up
        this_thread::sleep_until(nextTick);
    }
}

// Bytes inside the frames that are currently taken
long long usedMemory() {
    long long used = 0;
    for (const Frame& f : frames)
        if (f.pid != -1) used += config.memPerFrame;
    return used;
}

// Counts how many pages of a process are inside the frames
int residentPages(Process* p) {
    int count = 0;
    for (int i = 0; i < p->pageCount; i++)
        if (residentFrame(p, i) >= 0) count++;
    return count;
}

// process-smi from the main menu, a short memory summary like nvidia-smi
void printSystemSmi() {
    lock_guard<mutex> lock(mtx);

    int busy = 0;
    for (Process* p : cores)
        if (p != nullptr) busy++;
    long long used = usedMemory();
    int util = (int)(used * 100 / config.maxOverallMem);

    cout << "\n";
    cout << paint("---------------------------------------------", GRAY) << "\n";
    cout << paint("| PROCESS-SMI V01.00  Driver Version: 01.00 |", WHITE) << "\n";
    cout << paint("---------------------------------------------", GRAY) << "\n";
    cout << "CPU-Util: " << paint(to_string(busy * 100 / config.numCpu) + "%", YELLOW) << "\n";
    cout << "Memory Usage: " << paint(to_string(used) + "B", YELLOW) << " / "
         << paint(to_string(config.maxOverallMem) + "B", YELLOW) << "\n";
    cout << "Memory Util: " << paint(to_string(util) + "%", YELLOW) << "\n\n";
    cout << paint("=============================================", GRAY) << "\n";
    cout << "Running processes and memory usage:\n";
    cout << paint("---------------------------------------------", GRAY) << "\n";
    for (Process* p : processes) {
        if (p->core == -1) continue;
        cout << paint(padRight(p->name, 12), WHITE) << paint(to_string(p->memSize) + "B", YELLOW) << "\n";
    }
    cout << paint("---------------------------------------------", GRAY) << "\n\n";
}

// vmstat, the detailed memory, page and cpu tick numbers
void printVmStat() {
    lock_guard<mutex> lock(mtx);

    long long used = usedMemory();

    cout << "\n";
    cout << "Total memory: " << paint(to_string(config.maxOverallMem) + " bytes", YELLOW) << "\n";
    cout << "Used memory: " << paint(to_string(used) + " bytes", YELLOW) << "\n";
    // the specs call used memory the total active memory used by processes
    cout << "Active memory: " << paint(to_string(used) + " bytes", YELLOW) << "\n";
    cout << "Free memory: " << paint(to_string(config.maxOverallMem - used) + " bytes", YELLOW) << "\n";
    cout << "Idle cpu ticks: " << paint(to_string(idleTicks), YELLOW) << "\n";
    cout << "Active cpu ticks: " << paint(to_string(activeTicks), YELLOW) << "\n";
    cout << "Total cpu ticks: " << paint(to_string(idleTicks + activeTicks), YELLOW) << "\n";
    cout << "Num paged in: " << paint(to_string(pagesIn), YELLOW) << "\n";
    cout << "Num paged out: " << paint(to_string(pagesOut), YELLOW) << "\n\n";

    cout << "Active processes:\n";
    for (Process* p : processes) {
        if (p->core == -1) continue;
        cout << paint(padRight(p->name, 12), WHITE) << "Core: " << paint(to_string(p->core), YELLOW)
             << "    Pages in memory: " << paint(to_string(residentPages(p)) + " / " + to_string(p->pageCount), YELLOW)
             << "\n";
    }
    cout << "\nInactive processes:\n";
    for (Process* p : processes) {
        if (p->core != -1 || p->finished) continue;
        cout << paint(padRight(p->name, 12), WHITE) << paint("Waiting", CYAN)
             << "    Pages in memory: " << paint(to_string(residentPages(p)) + " / " + to_string(p->pageCount), YELLOW);
        if (!fitsInMemory(p)) cout << paint("    (bigger than main memory, can never run)", RED);
        cout << "\n";
    }
    cout << "\n";
}

// Builds the cpu usage and process list, colors are off for the log file
string buildReport(bool useColor) {
    lock_guard<mutex> lock(mtx);
    stringstream ss;

    int used = 0;
    for (Process* p : cores)
        if (p != nullptr) used++;

    ss << "CPU utilization: " << paint(to_string(used * 100 / config.numCpu) + "%", YELLOW, useColor) << "\n";
    ss << "Cores used: " << paint(to_string(used), YELLOW, useColor) << "\n";
    ss << "Cores available: " << paint(to_string(config.numCpu - used), YELLOW, useColor) << "\n\n";
    ss << paint(DIVIDER, GRAY, useColor) << "\n";

    ss << paint("Running processes:", CYAN, useColor) << "\n";
    for (Process* p : processes) {
        if (p->core == -1) continue;
        // pad before coloring so the color codes don't mess up the spacing
        ss << paint(padRight(p->name, 12), WHITE, useColor)
           << paint("(" + p->createdAt + ")", GRAY, useColor) << "    Core: "
           << paint(padRight(to_string(p->core), 6), YELLOW, useColor)
           << paint(padRight("Running", 18), CYAN, useColor)
           << paint(to_string(p->pc), YELLOW, useColor) << " / "
           << paint(to_string(p->code.size()), YELLOW, useColor) << "\n";
    }

    ss << "\n" << paint("Finished processes:", CYAN, useColor) << "\n";
    for (Process* p : processes) {
        if (!p->finished) continue;
        ss << paint(padRight(p->name, 12), WHITE, useColor)
           << paint("(" + p->finishedAt + ")", GRAY, useColor) << "    ";
        if (p->crashed) ss << paint(padRight("Memory violation", 18), RED, useColor);
        else ss << paint(padRight("Finished", 18), GREEN, useColor);
        ss << paint(to_string(p->pc), YELLOW, useColor) << " / "
           << paint(to_string(p->code.size()), YELLOW, useColor) << "\n";
    }
    ss << paint(DIVIDER, GRAY, useColor) << "\n";
    return ss.str();
}

// Prints the process details for process-smi
void printProcessSmi(Process* p) {
    lock_guard<mutex> lock(mtx);
    cout << "\nProcess name: " << paint(p->name, WHITE) << "\n";
    cout << "ID: " << paint(to_string(p->id), YELLOW) << "\n";
    cout << "Memory: " << paint(to_string(p->memSize) + " bytes", YELLOW) << " ("
         << p->pageCount << " page(s))\n";
    cout << "Status: ";
    if (p->crashed) cout << paint("Shut down (memory access violation)", RED) << "\n";
    else if (p->finished) cout << paint("Finished", GREEN) << "\n";
    else if (!fitsInMemory(p))
        cout << paint("Waiting, needs " + to_string(p->memSize) + " bytes but the main memory is only " +
                          to_string(config.maxOverallMem) + " bytes, so it can never run", RED) << "\n";
    else cout << paint("Running", CYAN) << "\n";
    cout << "Logs:\n";
    for (const string& log : p->logs) cout << log << "\n";
    cout << "\n";

    if (p->crashed) {
        cout << paint("Process shut down due to memory access violation error that occurred at " +
                          p->crashTime + ". " + p->crashAddr + " invalid.",
                      RED)
             << "\n\n";
    } else if (p->finished) {
        cout << paint("Finished!", GREEN) << "\n\n";
    } else {
        cout << "Current instruction line: " << paint(to_string(p->pc), YELLOW) << "\n";
        cout << "Lines of code: " << paint(to_string(p->code.size()), YELLOW) << "\n\n";
    }
}

// Opens a process screen until the user types exit
void openScreen(Process* p) {
    clearScreen();
    printProcessSmi(p);

    string cmd;
    while (true) {
        printPrompt();
        if (!getline(cin, cmd)) break;

        if (cmd == "process-smi") printProcessSmi(p);
        else if (cmd == "exit") break;
        else if (!cmd.empty()) cout << paint("Command not recognized", RED) << "\n";
    }

    // go back to the main menu
    clearScreen();
    printHeader();
}

int main() {
    enableColors();
    printHeader();

    string line;
    while (true) {
        printPrompt();
        if (!getline(cin, line)) break;

        // split the line into command, flag and name
        stringstream ss(line);
        string cmd, flag, name;
        ss >> cmd >> flag >> name;

        if (cmd.empty()) continue;
        if (cmd == "exit") break;

        if (cmd == "initialize") {
            if (initialized) {
                cout << paint("Already initialized", YELLOW) << "\n";
            } else if (!loadConfig()) {
                cout << paint("Could not open config.txt", RED) << "\n";
            } else {
                cores.assign(config.numCpu, nullptr);
                coreTicks.assign(config.numCpu, 0);
                // set up the main memory
                physical.assign(config.maxOverallMem, 0);
                frames.assign(config.maxOverallMem / config.memPerFrame, Frame());
                freeFrames.clear();
                loadOrder.clear();
                for (int f = 0; f < (int)frames.size(); f++) freeFrames.push_back(f);
                backingStore.clear();
                writeBackingStore(backingStoreText());  // the scheduler thread isn't running yet
                initialized = true;
                schedulerThread = thread(schedulerLoop);
                cout << paint("Initialized with " + to_string(config.numCpu) + " CPU(s) using " +
                              config.scheduler + " scheduler", GREEN) << "\n";
                cout << "Memory: " << paint(to_string(config.maxOverallMem), YELLOW) << " bytes, "
                     << paint(to_string(config.maxOverallMem / config.memPerFrame), YELLOW)
                     << " frame(s) of " << paint(to_string(config.memPerFrame), YELLOW) << " bytes\n";
            }
        } else if (!initialized) {
            cout << paint("Please type initialize first", RED) << "\n";
        } else if (cmd == "screen" && flag == "-s") {
            string sizeText;
            ss >> sizeText;
            if (name.empty() || sizeText.empty() || !isNumber(sizeText)) {
                cout << paint("Usage: screen -s <process name> <process memory size>", RED) << "\n";
            } else if (!validMemSize(numberOf(sizeText))) {
                cout << paint("invalid memory allocation", RED) << "\n";
            } else {
                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(mtx);
                    if (findProcess(name) == nullptr) p = createProcess(name, numberOf(sizeText));
                }
                if (p == nullptr) cout << paint("Process " + name + " already exists", RED) << "\n";
                else openScreen(p);
            }
        } else if (cmd == "screen" && flag == "-c") {
            // the instructions are the rest of the line, inside quotes
            string sizeText, rest;
            getline(ss, rest);
            rest = trim(rest);
            if (!rest.empty() && rest.front() == '"') {
                // no memory size given, like the examples in the specs:
                // screen -c process2 "DECLARE varA 10; ..."
                // the process gets the largest size it can, so addresses like 0x500 in the
                // specs' example are valid: 65536 bytes (the largest size in the specs), or
                // all of max-overall-mem if that is smaller, since a process bigger than the
                // main memory can never run
                long long biggest = min(MAX_PROCESS_MEM, config.maxOverallMem);
                sizeText = to_string(max(MIN_PROCESS_MEM, biggest));
            } else {
                // screen -c process2 256 "DECLARE varA 10; ..."
                size_t space = rest.find_first_of(" \t");
                sizeText = rest.substr(0, space);
                rest = (space == string::npos) ? "" : trim(rest.substr(space));
            }
            if (rest.size() >= 2 && rest.front() == '"' && rest.back() == '"')
                rest = rest.substr(1, rest.size() - 2);

            vector<Instruction> code;
            if (name.empty() || sizeText.empty() || !isNumber(sizeText) || !parseInstructions(rest, code)) {
                cout << paint("invalid command", RED) << "\n";
            } else if (!validMemSize(numberOf(sizeText))) {
                cout << paint("invalid memory allocation", RED) << "\n";
            } else {
                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(mtx);
                    if (findProcess(name) == nullptr) p = createUserProcess(name, numberOf(sizeText), code);
                }
                if (p == nullptr) cout << paint("Process " + name + " already exists", RED) << "\n";
                else openScreen(p);
            }
        } else if (cmd == "screen" && flag == "-r" && !name.empty()) {
            Process* p = nullptr;
            string crashMsg;
            {
                lock_guard<mutex> lock(mtx);
                p = findProcess(name);
                // finished processes can't be opened anymore
                if (p != nullptr && p->finished) {
                    if (p->crashed)
                        crashMsg = "Process " + p->name +
                                   " shut down due to memory access violation error that occurred at " +
                                   p->crashTime + ". " + p->crashAddr + " invalid.";
                    p = nullptr;
                }
            }
            if (!crashMsg.empty()) cout << paint(crashMsg, RED) << "\n";
            else if (p == nullptr) cout << paint("Process " + name + " not found.", RED) << "\n";
            else openScreen(p);
        } else if ((cmd == "screen" && flag == "-ls") || cmd == "screen-ls") {
            // screen-ls (no space) is how some of the quiz questions write it
            cout << buildReport(true);
        } else if (cmd == "process-smi") {
            printSystemSmi();
        } else if (cmd == "vmstat") {
            printVmStat();
        } else if (cmd == "scheduler-start" || cmd == "scheduler-test") {
            // scheduler-test is the name from MO1 and the one the quiz uses
            lock_guard<mutex> lock(mtx);
            if (generating) cout << paint("Scheduler is already generating processes", YELLOW) << "\n";
            else {
                generating = true;
                batchTicks = 0;
                cout << paint("Started generating processes", GREEN) << "\n";
            }
        } else if (cmd == "scheduler-stop") {
            lock_guard<mutex> lock(mtx);
            if (!generating) cout << paint("Scheduler is not generating processes", YELLOW) << "\n";
            else { generating = false; cout << paint("Stopped generating processes", GREEN) << "\n"; }
        } else if (cmd == "report-util") {
            ofstream out("csopesy-log.txt");
            out << buildReport(false);  // no color codes in the text file
            // show the full path so the user knows where the file went
            cout << paint("Report generated at " + filesystem::absolute("csopesy-log.txt").string() + "!", GREEN) << "\n";
        } else {
            cout << paint("Command not recognized", RED) << "\n";
        }
    }

    // stop the scheduler thread before closing
    running = false;
    if (schedulerThread.joinable()) schedulerThread.join();
    return 0;
}
