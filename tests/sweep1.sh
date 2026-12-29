#!/bin/bash
r=$1; d=sweep/$r; mkdir -p $d
SETGLOBAL=90=1 TELEPORT=3000=$r timeout 120 ./build/kq6 -d data -i tests/sweep.txt -o $d > $d/log 2>&1
echo "$r exit $?"
