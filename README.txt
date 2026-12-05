CSOPESY MO2 - Multitasking OS
OS emulator with a CPU scheduler, command line interface, and memory management

Group members:
- Justin Ice David
- Kryster Knowell Limpin
- Keith Railey Singson

Section S04, Group 10

Entry file: main.cpp (the main function is at the bottom of this file)

How to build in VS Code (needs WinLibs g++ in C:\winlibs\bin):
  Open this folder in VS Code and press F5. It builds csopesy.exe and opens it
  in a console window. If your WinLibs is somewhere else, change the paths in
  .vscode/tasks.json and .vscode/launch.json

  Note: the old MinGW g++ (version 6.3) does not support std::thread, so use
  WinLibs or another recent compiler

How to build from a terminal:
  g++ -std=c++17 -O2 -static main.cpp -o csopesy

How to run:
  1. Keep config.txt in the same folder you run csopesy.exe from
  2. Run csopesy.exe
  3. Type "initialize" first, then use the other commands

Main menu commands:
  initialize                       reads config.txt and starts the CPU scheduler
  screen -s <name> <size>          makes a process with that much memory and opens its screen
  screen -c <name> <size> "<ins>"  makes a process that runs the instructions you type
                                   (<size> is optional, it uses 65536, or max-overall-mem if that is smaller)
  screen -r <name>                 reopens the screen of a process that hasn't finished
  screen -ls                       shows CPU utilization and running/finished processes
                                   (screen-ls without the space also works)
  scheduler-start                  starts making dummy processes every batch-process-freq ticks
                                   (scheduler-test is the same command)
                                   (the first one is made batch-process-freq ticks after you type it)
  scheduler-stop                   stops making dummy processes
  process-smi                      memory summary and the running processes
  vmstat                           detailed memory (total, used/active, free), page, and cpu tick numbers
  report-util                      saves the screen -ls output to csopesy-log.txt
  exit                             closes the emulator

Process screen commands:
  process-smi         shows the process info and its logs
  exit                goes back to the main menu

Process instructions:
  PRINT("text")       plain message
  PRINT("text" + var) message followed by the value of a variable
  PRINT(var)          value of a variable
  DECLARE var value   declares a uint16 variable
  ADD varA varB value varA = varB + value
  SUBTRACT varA varB value  varA = varB - value
  SLEEP ticks         sleeps for that many cpu ticks
  READ var 0xADDR     reads the uint16 at the address into the variable
  WRITE 0xADDR value  writes a uint16 to the address, the value can be a variable or a number
  FOR is only used by the dummy processes from scheduler-start

screen -c example (the instructions are separated by semicolons, 1 to 50 of them):
  screen -c process2 2048 "DECLARE varA 10; DECLARE varB 5; ADD varA varA varB; WRITE 0x500 varA; READ varC 0x500; PRINT(\"Result: \" + varC)"
  screen -c process2 "DECLARE varA 10; DECLARE varB 5; ADD varA varA varB; WRITE 0x500 varA; READ varC 0x500; PRINT(\"Result: \" + varC)"
  Both print "Result: 15". The second one has no size, so it gets 65536 bytes (the
  largest size the specs allow), or all of max-overall-mem if that is smaller.
  With a size below 2048 the process shuts down with a memory access violation, because
  0x500 (1280) is outside its memory

config.txt memory values:
  - every memory value must be a power of 2. Values below the specs' 64 bytes are
    accepted for max-overall-mem and mem-per-frame (the quiz uses mem-per-frame 8)
  - min-mem-per-proc and max-mem-per-proc below 64 are raised to 64, because a
    process needs 64 bytes for its symbol table. Above 65536 they are lowered to 65536
  - initialize prints a note for every value it had to change

Memory:
  - a process memory size must be a power of 2 from 64 to 65536 bytes, otherwise
    the console prints "invalid memory allocation"
  - every process gets its own memory of that size, split into pages of
    mem-per-frame bytes. One page fits in one frame
  - the first 64 bytes of page 0 are the symbol table, it holds 32 uint16
    variables and every variable takes 2 bytes
  - every page table entry has a valid-invalid bit, a frame number and a dirty
    (modify) bit. When a process starts, all its pages are invalid (demand paging)
  - a page that is not in a frame causes a page fault. The page is loaded from
    the backing store into the first frame of the free-frame list. Every page of a
    process is put in the backing store (as zeros) when the process is created
  - if there is no free frame, the page that has been in memory the longest is
    the victim (FIFO). It is only written back to the backing store if it is dirty
  - when a process finishes, its frames go back to the end of the free-frame list
  - reading or writing an address outside the process memory shuts the process
    down with a memory access violation error
  - memory is given to a process when it is assigned a CPU worker. A process that
    is bigger than max-overall-mem can never be given its memory, so it waits in
    the ready queue forever and the cores skip it. If every process is too big,
    no process can run and the CPU stays at 0% (a deadlock)

Notes:
  - One CPU tick is 100 ms of real time (TICK_MS at the top of main.cpp). The time
    spent doing a tick counts toward the 100 ms, so ticks stay on schedule
  - FOR loops are unrolled into a flat instruction list when a process is created
  - csopesy-backing-store.txt lists every page of every process that is still
    running. A page with nothing written to it is shown as "all zeros" to keep the
    file small. The file is updated at the end of a tick when the backing store
    changed, at most once every 100 ms of real time (BACKING_WRITE_MS in main.cpp)
