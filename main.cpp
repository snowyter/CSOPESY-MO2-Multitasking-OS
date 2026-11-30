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
const string LAST_UPDATED = "12-01-2026";

// where the pages that are not in main memory are saved
const string BACKING_FILE = "csopesy-backing-store.txt";

// every process starts with a 64 byte symbol table segment for its variables
const int SYMBOL_TABLE_BYTES = 64;
const int MAX_VARIABLES = 32;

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
    long long stamp = 0;  // last time this frame was used, for the replacement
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
    long long wakeTick = 0;  // tick when a sleeping process can run again
    long long delayLeft = 0; // busy waiting ticks before the next instruction

    // memory of this process
    long long memSize = 0;      // bytes the process asked for
    int pageCount = 0;          // memSize / mem-per-frame
    vector<int> pageTable;      // page number -> frame number, -1 if not in memory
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
int nextId = 1;
int nextBatchNum = 1;

// the main memory and the backing store
vector<uint8_t> physical;                   // every frame, one after the other
vector<Frame> frames;                       // says which page each frame holds
map<string, vector<uint8_t>> backingStore;  // pages saved in csopesy-backing-store.txt
long long frameClock = 0;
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

// Memory sizes must be a power of 2 between 64 bytes and 65536 bytes
bool validMemSize(long long size) {
    if (size < 64 || size > 65536) return false;
    return (size & (size - 1)) == 0;
}

// Reads config.txt, returns false if the file is missing
bool loadConfig() {
    ifstream file("config.txt");
    if (!file) return false;

    string key, value;
    while (file >> key >> value) {
        // take off the quotes around values like "rr"
        if (value.size() >= 2 && value.front() == '"') value = value.substr(1, value.size() - 2);

        if (key == "num-cpu") config.numCpu = stoi(value);
        else if (key == "scheduler") config.scheduler = value;
        else if (key == "quantum-cycles") config.quantum = stoll(value);
        else if (key == "batch-process-freq") config.batchFreq = stoll(value);
        else if (key == "min-ins") config.minIns = stoll(value);
        else if (key == "max-ins") config.maxIns = stoll(value);
        else if (key == "delay-per-exec" || key == "delays-per-exec") config.delay = stoll(value);
        else if (key == "max-overall-mem") config.maxOverallMem = stoll(value);
        else if (key == "mem-per-frame") config.memPerFrame = stoll(value);
        else if (key == "min-mem-per-proc") config.minMemPerProc = stoll(value);
        else if (key == "max-mem-per-proc") config.maxMemPerProc = stoll(value);
    }

    // keep the values in their allowed ranges
    if (config.numCpu < 1) config.numCpu = 1;
    if (config.numCpu > 128) config.numCpu = 128;
    if (config.quantum < 1) config.quantum = 1;
    if (config.batchFreq < 1) config.batchFreq = 1;
    if (config.minIns < 1) config.minIns = 1;
    if (config.maxIns < config.minIns) config.maxIns = config.minIns;
    if (config.delay < 0) config.delay = 0;

    // memory values are powers of 2, so a bad one goes back to the default
    if (!validMemSize(config.maxOverallMem)) config.maxOverallMem = 16384;
    if (!validMemSize(config.memPerFrame)) config.memPerFrame = 256;
    if (!validMemSize(config.minMemPerProc)) config.minMemPerProc = 256;
    if (!validMemSize(config.maxMemPerProc)) config.maxMemPerProc = 4096;
    if (config.minMemPerProc < 64) config.minMemPerProc = 64;
    if (config.maxMemPerProc < config.minMemPerProc) config.maxMemPerProc = config.minMemPerProc;
    if (config.memPerFrame > config.maxOverallMem) config.memPerFrame = config.maxOverallMem;
    return true;
}

//--------------------------------------------------------------------------
// memory manager
//--------------------------------------------------------------------------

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

// Saves every page of the backing store to csopesy-backing-store.txt
void saveBackingStore() {
    ofstream out(BACKING_FILE);
    out << "csopesy backing store\n";
    out << "page size: " << config.memPerFrame << " bytes\n";
    out << "pages: " << backingStore.size() << "\n";
    for (map<string, vector<uint8_t>>::iterator it = backingStore.begin(); it != backingStore.end(); ++it) {
        out << it->first << " |";
        for (uint8_t b : it->second) out << " " << hexByte(b);
        out << "\n";
    }
}

// Finds the frame a page is in, -1 if the page is not in memory
int residentFrame(Process* p, int page) {
    if (page < 0 || page >= p->pageCount) return -1;
    int f = p->pageTable[page];
    if (f < 0) return -1;
    // the frame may have been taken by another process since
    if (frames[f].pid != p->id || frames[f].page != page) return -1;
    return f;
}

// Picks a frame for a new page, evicting the least recently used one
int pickFrame() {
    for (int f = 0; f < (int)frames.size(); f++)
        if (frames[f].pid == -1) return f;

    // no free frame, so take the one that has not been used for the longest time
    int victim = 0;
    for (int f = 1; f < (int)frames.size(); f++)
        if (frames[f].stamp < frames[victim].stamp) victim = f;

    // copy the victim back to the backing store
    Process* owner = byId[frames[victim].pid];
    if (owner != nullptr) {
        vector<uint8_t> bytes(physical.begin() + victim * config.memPerFrame,
                              physical.begin() + (victim + 1) * config.memPerFrame);
        backingStore[pageKey(owner, frames[victim].page)] = bytes;
        owner->pageTable[frames[victim].page] = -1;
    }
    pagesOut++;
    return victim;
}

// Brings a page from the backing store into a frame
int pageFault(Process* p, int page) {
    int f = pickFrame();
    vector<uint8_t>& bytes = backingStore[pageKey(p, page)];
    bytes.resize(config.memPerFrame, 0);

    copy(bytes.begin(), bytes.end(), physical.begin() + f * config.memPerFrame);
    frames[f].pid = p->id;
    frames[f].page = page;
    frames[f].stamp = ++frameClock;
    p->pageTable[page] = f;
    pagesIn++;
    saveBackingStore();
    return f;
}

// Reads one byte from the memory of a process, false if the address is invalid
bool memRead(Process* p, int addr, uint8_t& out) {
    if (addr < 0 || addr >= p->memSize) return false;
    int page = addr / (int)config.memPerFrame;
    int f = residentFrame(p, page);
    if (f < 0) f = pageFault(p, page);
    if (f < 0) return false;
    out = physical[f * config.memPerFrame + addr % config.memPerFrame];
    return true;
}

// Writes one byte to the memory of a process, false if the address is invalid
bool memWrite(Process* p, int addr, uint8_t value) {
    if (addr < 0 || addr >= p->memSize) return false;
    int page = addr / (int)config.memPerFrame;
    int f = residentFrame(p, page);
    if (f < 0) f = pageFault(p, page);
    if (f < 0) return false;
    physical[f * config.memPerFrame + addr % config.memPerFrame] = value;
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
    for (int f = 0; f < (int)frames.size(); f++) {
        if (frames[f].pid == p->id) {
            frames[f].pid = -1;
            frames[f].page = -1;
            frames[f].stamp = 0;
        }
    }
    for (int i = 0; i < p->pageCount; i++) backingStore.erase(pageKey(p, i));
    saveBackingStore();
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
        out = stoll(s);
        return true;
    }
    return getVar(p, s, out);
}

//--------------------------------------------------------------------------
// processes
//--------------------------------------------------------------------------

// Makes a random instruction, FOR loops can nest up to 3 deep
Instruction randomInstruction(const string& procName, int depth) {
    const string varNames[] = {"x", "y", "z"};
    Instruction ins;

    // only allow FOR if we haven't hit the nesting limit yet
    int pick = (int)randRange(0, depth < 3 ? 5 : 4);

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
    } else {
        ins.type = "FOR";
        ins.repeats = (int)randRange(1, 3);
        int bodySize = (int)randRange(1, 3);
        for (int i = 0; i < bodySize; i++)
            ins.body.push_back(randomInstruction(procName, depth + 1));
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

// Rolls a memory size for a new dummy process
long long randMemSize() {
    int steps = 0;
    for (long long m = config.minMemPerProc; m <= config.maxMemPerProc; m *= 2) steps++;
    return config.minMemPerProc * (1LL << randRange(0, steps - 1));
}

// Creates a process with random instructions and puts it in the ready queue
Process* createProcess(const string& name, long long memSize) {
    Process* p = new Process();
    p->name = name;
    p->id = nextId++;
    p->createdAt = timestamp();

    // keep adding random instructions until we reach the target count
    long long count = randRange(config.minIns, config.maxIns);
    while ((long long)p->code.size() < count)
        flatten(randomInstruction(name, 0), p->code);
    p->code.resize((size_t)count);  // cut off extra lines from the last loop

    // give the process its memory, all of its pages start in the backing store
    p->memSize = memSize;
    p->pageCount = (int)(memSize / config.memPerFrame);
    p->pageTable.assign(p->pageCount, -1);
    for (int i = 0; i < p->pageCount; i++)
        backingStore[pageKey(p, i)] = vector<uint8_t>(config.memPerFrame, 0);
    saveBackingStore();

    processes.push_back(p);
    byId[p->id] = p;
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
        setVar(p, ins.args[0], stoll(ins.args[1]));
    } else if (ins.type == "ADD" || ins.type == "SUBTRACT") {
        long long a = 0, b = 0;
        readOperand(p, ins.args[1], a);
        readOperand(p, ins.args[2], b);
        setVar(p, ins.args[0], ins.type == "ADD" ? a + b : a - b);
    } else if (ins.type == "SLEEP") {
        p->wakeTick = cpuTicks + stoll(ins.args[0]);
    }

    p->pc++;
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

// Gives every idle core the next process in the ready queue
void fillIdleCores() {
    for (int c = 0; c < config.numCpu; c++) {
        if (cores[c] == nullptr && !readyQueue.empty()) {
            cores[c] = readyQueue.front();
            readyQueue.pop_front();
            cores[c]->core = c;
            coreTicks[c] = 0;
        }
    }
}

// Background loop that ticks the cpu and runs the processes on each core
void schedulerLoop() {
    while (running) {
        {
            lock_guard<mutex> lock(mtx);

            // make a new dummy process every batch-process-freq ticks
            if (generating && cpuTicks % config.batchFreq == 0)
                createProcess(nextBatchName(), randMemSize());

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

            for (int c = 0; c < config.numCpu; c++) {
                Process* p = cores[c];
                if (p == nullptr) continue;
                coreTicks[c]++;

                // busy waiting, the process keeps the core but does nothing
                if (p->delayLeft > 0) {
                    p->delayLeft--;
                } else {
                    execute(p, c);
                    p->delayLeft = config.delay;
                }

                if (p->pc >= (int)p->code.size()) {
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

            // count the cores that worked and the ones that sat idle
            int busy = 0;
            for (Process* p : cores)
                if (p != nullptr) busy++;
            activeTicks += busy;
            idleTicks += config.numCpu - busy;

            // refill right away so cores don't sit empty until the next tick
            fillIdleCores();

            cpuTicks++;
        }
        this_thread::sleep_for(chrono::milliseconds(TICK_MS));
    }
}

// Bytes inside the frames that are currently taken
long long usedMemory() {
    long long used = 0;
    for (const Frame& f : frames)
        if (f.pid != -1) used += config.memPerFrame;
    return used;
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
           << paint(to_string(p->pc), YELLOW, useColor) << " / "
           << paint(to_string(p->code.size()), YELLOW, useColor) << "\n";
    }

    ss << "\n" << paint("Finished processes:", CYAN, useColor) << "\n";
    for (Process* p : processes) {
        if (!p->finished) continue;
        ss << paint(padRight(p->name, 12), WHITE, useColor)
           << paint("(" + p->finishedAt + ")", GRAY, useColor) << "    "
           << paint("Finished", GREEN, useColor) << "    "
           << paint(to_string(p->pc), YELLOW, useColor) << " / "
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
    cout << "Logs:\n";
    for (const string& log : p->logs) cout << log << "\n";
    cout << "\n";

    if (p->finished) {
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
                backingStore.clear();
                saveBackingStore();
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
            if (name.empty() || sizeText.empty()) {
                cout << paint("Usage: screen -s <process name> <process memory size>", RED) << "\n";
            } else if (!validMemSize(stoll(sizeText))) {
                cout << paint("invalid memory allocation", RED) << "\n";
            } else {
                Process* p = nullptr;
                {
                    lock_guard<mutex> lock(mtx);
                    if (findProcess(name) == nullptr) p = createProcess(name, stoll(sizeText));
                }
                if (p == nullptr) cout << paint("Process " + name + " already exists", RED) << "\n";
                else openScreen(p);
            }
        } else if (cmd == "screen" && flag == "-r" && !name.empty()) {
            Process* p = nullptr;
            {
                lock_guard<mutex> lock(mtx);
                p = findProcess(name);
                // finished processes can't be opened anymore
                if (p != nullptr && p->finished) p = nullptr;
            }
            if (p == nullptr) cout << paint("Process " + name + " not found.", RED) << "\n";
            else openScreen(p);
        } else if (cmd == "screen" && flag == "-ls") {
            cout << buildReport(true);
        } else if (cmd == "scheduler-start") {
            lock_guard<mutex> lock(mtx);
            if (generating) cout << paint("Scheduler is already generating processes", YELLOW) << "\n";
            else { generating = true; cout << paint("Started generating processes", GREEN) << "\n"; }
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
