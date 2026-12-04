# DESIGN

## CLI

    --log FILE

Logs received serial data to the specified file.

    --no-auto-connect

Disables auto-connect when only one port is available and auto-reconnect when
the connection is lost.

    --no-date, --no-time, --no-datetime, --no-columns

Hides date, time, and/or type columns from the output.

    --no-style

Disables ASCII escape codes.

    --show-all

Do not filter out likely-empty ports from the select list.

## TUI

### Connect

If no ports:

    No ports detected.  Rescanning... (press <C-c> to quit)

If one port, automatically select and connect.

If multiple ports:

    Available ports:
     1) /dev/sdb1: CIRCUITPY
     2) /dev/sdb2: RPI-RP2
    Select a port:

If a baud rate is needed (not USB CDC):

    Enter a baud rate:

### Perturbation and Response

Info `i` messages are muted.  Error `e` messages are in red.  Perturb/Response
messages `$`/`>` are normal.  The prompt line is emphasized.  Scrolling starts
from the line above the prompt line.  The prompt line time updates live.

    2026-11-30 12:31:02 i Connected to /dev/sdb1 CIRCUITPY
    2026-11-30 12:31:02 i Type /help for a list of commands
    2026-11-30 12:32:25 > msg 1
    2026-11-30 12:32:26 > msg 2
    2026-11-30 12:32:31 > msg 3
    2026-11-30 12:33:10 > msg 4
    2026-11-30 12:34:56 $ request 1
    2026-11-30 12:34:58 > response 1
    2026-11-30 12:35:02 e Lost connection to /dev/sdb1 CIRCUITPY
    2026-11-30 12:35:02 i Attempting reconnect... (/select to choose new device)
    2026-11-30 12:35:04 $ typing...

The `/info` command:

    2026-12-02 04:16:56 i Connected to /dev/sdb1 CIRCUITPY
    2026-12-02 04:16:56 i Additional information:
    2026-12-02 04:16:56 i       Baud rate: None (CDC)
    2026-12-02 04:16:56 i    Manufacturer: Unknown
    2026-12-02 04:16:56 i         Product: Unknown
    2026-12-02 04:16:56 i   Serial Number: Unknown

In general, other commands should follow the philosophy that no news is good
news (i.e. don't print acknowledgements, just errors).

#### No Escape Codes

    2026-11-30 12:31:02 i Connected to /dev/sdb1 CIRCUITPY
    2026-11-30 12:31:02 i Type /help for a list of commands
    2026-11-30 12:32:25 > msg 1
    2026-11-30 12:32:26 > msg 2
                        $ req
    2026-11-30 12:32:31 > msg 3
                        $ reques
    2026-11-30 12:33:10 > msg 4
                        $ request 1 (sent 2026-11-30 12:34:56)
    2026-11-30 12:34:58 > response 1
    2026-11-30 12:35:02 e Lost connection to /dev/sdb1 CIRCUITPY
    2026-11-30 12:35:02 i Attempting reconnect... (/select to choose new device)
                        $ typing...

Typing puts text into the typing buffer.  The prompt `$` is only shown if the
typing buffer is not empty.  Sending clears the typing buffer.  The buffer is
reprinted if the user is interrupted by a received message.

### Commands

    /clear

Clears the terminal.

    /column (date|time|type)...

Toggles the date/time/type columns.

    /delimiter ( |0|,|\t)

Changes the column delimiter between spaces, null chars, commas, and tabs.

    /exit, <C-c>, <C-\>

Closes the program.

    /help

Displays available commands.

    /info

Displays info about the selected port.

    /log [FILE]

Begins logging serial data to FILE, replacing previous log file if it exists.
Halts logging if no FILE is given.

    /select

Returns to the port select menu.

    /style

Toggles ASCII escape codes.

# ANALYSIS

## Language

This program is not complicated, but it is low level and should be fast.  The
candidate languages are C, C++, Rust, and Lua.  Any of them should work.
