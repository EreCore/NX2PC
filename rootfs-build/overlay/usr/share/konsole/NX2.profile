# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC 0.6.3 (T04): Konsole profile for software rendering on the
# Switch 2 (Konsole 26.08, KWin on llvmpipe). Default profile through
# /etc/xdg/konsolerc. Konsole > Settings > Edit Current Profile changes it
# (Konsole then writes the user's copy to ~/.local/share/konsole).
#
# What made Konsole stutter while typing and scrolling (hardware 0.6.2,
# session-000027: up to 2 200 syscalls/s in Konsole's main thread):
#  - BidiRenderingEnabled (Konsole's default): every changed line is laid out
#    with QTextLayout (bidirectional text shaping) instead of being drawn as
#    plain runs of cells - by far the most expensive part of a repaint.
#  - the text filters (UnderlineLinks/UnderlineFiles/ColorFilter): after
#    every output burst Konsole runs their regular expressions over the whole
#    visible screen. W^X policy allows no executable memory, so PCRE2 has no JIT
#    ("executable anonymous memory refused (JIT)" in the session log) and
#    interprets each pattern. The file filter also lists the shell's current
#    directory for each pass.
#  - blinking/animated cursor and blinking text: a timer repaints the cursor
#    cell twice a second (and KWin composites a new frame each time), even
#    in an idle window; the animated cursor redraws on every frame of its
#    movement.
#  - HighlightScrolledLines: a fading marker over lines that scroll into
#    view - one more timer-driven repaint per scroll step.
#  - ShowTerminalSizeHint / DimWhenInactive: an overlay while resizing and a
#    full repaint of the terminal on every focus change.
# Opacity/blur: Konsole's Breeze color scheme is opaque (Opacity=1, no blur,
# no wallpaper) - nothing behind the terminal has to be blended.
# Scrollback: 2 000 lines in memory (HistoryMode=1).

[General]
Name=NX2
Parent=FALLBACK/
Command=/bin/bash
Environment=TERM=xterm-256color,COLORTERM=truecolor
LocalTabTitleFormat=%d : %n
RemoteTabTitleFormat=(%u) %H
ShowTerminalSizeHint=false
DimWhenInactive=false
TerminalCenter=false
TerminalMargin=2
SemanticHints=0
SemanticInputClick=false

[Appearance]
ColorScheme=Breeze
Font=Hack,11
AntiAliasFonts=true
BoldIntense=true
UseFontLineChararacters=false
LineSpacing=0
BorderWhenActive=false

[Cursor Options]
CursorShape=0

[Scrolling]
HistoryMode=1
HistorySize=2000
HighlightScrolledLines=false
ScrollBarPosition=1
ReflowLines=true

[Terminal Features]
BlinkingCursorEnabled=false
AnimatingCursorEnabled=false
BlinkingTextEnabled=false
BidiRenderingEnabled=false
FlowControlEnabled=true
UrlHintsModifiers=0
VerticalLine=false

[Interaction Options]
UnderlineLinksEnabled=false
UnderlineFilesEnabled=false
ColorFilterEnabled=false
OpenLinksByDirectClickEnabled=false
AllowEscapedLinks=false
AutoCopySelectedText=false
TrimTrailingSpacesInSelectedText=true

[Keyboard]
KeyBindings=default

[Encoding Options]
DefaultEncoding=UTF-8
