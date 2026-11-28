echo BEGIN-OUT
echo gmux-$((6 * 7))
seq 1 2000 | sort -rn | head -n 3
mkdir -p gw && cd gw && for i in 1 2 3 4 5; do echo line$i > f$i; done && cat f1 f2 f3 f4 f5 | wc -l
printf "%s\n" a b c | tr a-z A-Z
expr 17 \* 3
(seq 1 100 | wc -l) &
wait
sha256sum f3
cd .. && rm -rf gw
echo FINISH
