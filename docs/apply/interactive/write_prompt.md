---
title: interactive / write_prompt
---
# write_prompt

### NAME

    write_prompt - called when the parser wants a prompt to be written.

### SYNOPSIS

    void write_prompt( void );

### DESCRIPTION

    If  write_prompt  is present in the player object, the driver will call
    it whenever the default prompt would normally be printed.   The  driver
    will not call write_prompt when the player is in input_to or ed.

    write_prompt() runs on an evaluation budget of its own (`maximum
    evaluation cost`), not on what the command before it left over, so a
    command that ran out of time does not take the prompt down with it. If
    write_prompt() itself raises an error, the driver stops calling it for
    that player and prints the default prompt from then on.

### AUTHOR

    Truilkan@TMI

