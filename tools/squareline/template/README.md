# __UI_PROJECT_NAME__

An espix app made in SquareLine Studio. `ui/` is SquareLine's, rewritten by
every *Export > Export UI Files*; `main.c`, `lv_conf.h` and `CMakeLists.txt` are
the app's own.

It builds against an espix checkout whose firmware has been built once (that
fetches LVGL): `@ESPIX_ROOT@`, or wherever `ESPIX_ROOT` points.

    sh build.sh                       # for the ESP32-S31; sh build.sh esp32s3 for the S3
    sh deploy.sh esp@192.168.1.50     # build, copy it over, add it to the start menu
    sh deploy.sh s3 esp32s3           # an ssh alias does as well

On the board it is under Start > Applications, and opens as a window of the
project's size; where no desktop runs it takes the screen. Ctrl-C, `kill` or the
window's close button ends it.

When a board says it was "built for an older espix", deploy it again.

The built-in Montserrat sizes are all enabled in `lv_conf.h`, and the link keeps
only those the UI uses. Images and fonts made in SquareLine are compiled in.
