#!/bin/bash
# runs the named recipes inside the image, one log and one status line each
for r in "$@"; do
	mkdir -p /out/$r
	bash /recipes/$r.sh > /out/$r/build.log 2>&1
	rc=$?
	echo "$r rc=$rc $(ls /out/$r | tr '\n' ' ')" >> /out/status.txt
done
echo finished >> /out/status.txt
