# NAME

crial - serial debugger.

# SYNOPSIS

    crial [--no-style] [--no-auto-connect] [--show-all]
           [--no-date] [--no-time] [--no-datetime] [--no-columns]
           [--log FILE]

# DESCRIPTION

Crial is a serial debugger interface that sends and receives serial messages.
It connects and reconnects to serial devices automatically and exists as both
a CLI and a simple TUI.

## CONNECT STAGE

If no ports are detected crial will block and rescan periodically.

    No ports detected.  Rescanning... (press <C-c> to quit)

If one port is detected, crial automatically selects and connects to it.

If multiple ports are detected, crial prompts the user:

    Available ports:
     1) /dev/sdb1: CIRCUITPY
     2) /dev/sdb2: RPI-RP2
    Select a port:

Ditto if a baud rate is needed:

    Enter a baud rate:

## PERTURBATION AND RESPONSE STAGE

Info `i` messages are muted in color.  Error `e` messages are in red. Perturb
`$` and Response `>` messages are normal text.  The prompt line is emphasized
and always sticks to the bottom of the terminal.  Its timestamp updates live.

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

The `/info` command prints serial information:

    2026-12-02 04:16:56 i Connected to /dev/sdb1 CIRCUITPY
    2026-12-02 04:16:56 i Additional information:
    2026-12-02 04:16:56 i       Baud rate: None (CDC)
    2026-12-02 04:16:56 i    Manufacturer: Unknown
    2026-12-02 04:16:56 i         Product: Unknown
    2026-12-02 04:16:56 i   Serial Number: Unknown

Other commands follow the philosophy that no news is good news (i.e. don't
print acknowledgements, just errors).

If styling is turned off (i.e. no terminal escape codes) the same interface is
printed as such:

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

## COMMANDS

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

## CONTROLS

Crial supports many common text navigation patterns:

1.  `<Home>` or `<C-a>`: Go to start of line.
1.  `<End>` or `<C-e>`: Go to end of line.
1.  `<C-Left>` and `<C-Right>`: Jump left and right by entire words.
1.  `<C-Backspace>` or `<C-w>`: Delete a whole word before the cursor.
1.  `<C-Delete>`: Delete a whole word after the cursor.
1.  `<C-u>`: Delete to start of line.
1.  `<C-k>`: Delete to end of line.
1.  `<C-Up>` and `<C-Down>`: Navigate command history.

# FLAGS AND OPTIONS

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
