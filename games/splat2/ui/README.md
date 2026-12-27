# Launcher layout

`layout.ini` here moves, resizes, fades, hides, re-texts or re-colours the elements of the launcher's main menu and
save screen, or gives them another picture. It is written by the layout editor:

    python tools\90_ui_editor.py

The launcher (games/splat2/save_picker.cpp, `ui_begin` / `ui_end`) reads it at start and again whenever it changes, so
a running launcher shows each Save within a second. The release packer (tools/87) copies it with the pictures in
`img\` to `build\splat2\bin\assets\ui\`.

`img\`: only pictures made for this project (your own art, or art you may share). Never put art taken from the game
files here: this folder is in git and in the release. The editor's layer pictures (`logs\ui_layers\`) are drawn from
your own game files and stay on your PC.
