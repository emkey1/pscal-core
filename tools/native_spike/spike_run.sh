#!/bin/bash
# usage: spike_run.sh prog args...   (in ~/pscal/umb/Tests/vm_bench/fpc)
set -u
U=$HOME/pscal/umb; B=$U/build/bin/pascal-spike; P=$1; shift
export PASCAL_LIB_DIR=$U/lib/pascal
W=$HOME/pscal/spike; mkdir -p $W
FLAGS=$(grep -E "^C_DEFINES|^C_INCLUDES" $U/build/CMakeFiles/pscal_pascal_static.dir/flags.make | sed 's/^[A-Z_]* = //' | tr '\n' ' ')
PSCAL_EMIT_C=$W/$P.c $B --no-cache $P.pas "$@" || exit 1
s=$(date +%s%N); eval gcc -O2 -std=gnu11 -fPIC -shared -w $FLAGS -o $W/$P.so $W/$P.c || exit 1
echo "cc $(( ($(date +%s%N)-s)/1000000 )) ms, $(wc -l < $W/$P.c) lines, steps: $(grep -c '^    STEP' $W/$P.c)"
s=$(date +%s%N); $B --no-cache $P.pas "$@" > $W/$P.vm.out 2>&1; echo "vm     $(( ($(date +%s%N)-s)/1000000 )) ms"
s=$(date +%s%N); PSCAL_NATIVE_LIB=$W/$P.so $B --no-cache $P.pas "$@" > $W/$P.nat.out 2>&1; echo "native $(( ($(date +%s%N)-s)/1000000 )) ms"
cmp -s $W/$P.vm.out $W/$P.nat.out && echo "same output" || { echo OUTPUT DIFFERS; head -5 $W/$P.vm.out $W/$P.nat.out; }
