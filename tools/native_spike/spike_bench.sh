#!/bin/bash
set -u
U=$HOME/pscal/umb; B=$U/build/bin/pascal-spike; W=$HOME/pscal/spike
export PASCAL_LIB_DIR=$U/lib/pascal
cd $U/Tests/vm_bench/fpc
for spec in "06_fannkuch" "03_recursion" "10_spectral 400"; do
  set -- $spec; P=$1; shift
  bash ~/pscal/spike_run.sh $P 5 > /dev/null 2>&1   # regenerate .so (args don't change the code)
  s=$(date +%s%N); $B --no-cache $P.pas "$@" > $W/$P.vmfull.out 2>&1; v=$(( ($(date +%s%N)-s)/1000000 ))
  s=$(date +%s%N); PSCAL_NATIVE_LIB=$W/$P.so $B --no-cache $P.pas "$@" > $W/$P.natfull.out 2>&1; n=$(( ($(date +%s%N)-s)/1000000 ))
  c=$(cmp -s $W/$P.vmfull.out $W/$P.natfull.out && echo same || echo DIFFERS)
  echo "$P vm=${v}ms native=${n}ms $c"
done
echo BENCH_DONE
