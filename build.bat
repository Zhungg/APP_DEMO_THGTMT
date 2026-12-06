@echo off
rem Build attcard_gui.exe voi MinGW gcc. SQLite bien dich mot lan thanh sqlite3.o.
rem att_proto.c/h: ban sao giao thuc UART cua firmware (AttendanceCard\att_proto.c).
if not exist sqlite\sqlite3.o gcc -O2 -c sqlite\sqlite3.c -o sqlite\sqlite3.o
gcc -std=gnu99 -O2 -Wall -mwindows -I. -o attcard_gui.exe attcard_gui.c att_proto.c sqlite\sqlite3.o -lcomctl32 -lgdi32
gcc -std=gnu99 -O2 -Wall -mwindows -I. -o attcard_ble.exe attcard_ble.c sqlite\sqlite3.o -lcomctl32 -lgdi32
gcc -std=gnu99 -O2 -Wall -I. -o att_cli.exe att_cli.c att_proto.c sqlite\sqlite3.o
