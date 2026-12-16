# sbpipe - character device kieu pipe (Bai tap lon LDD, HK I 2026-2027)

`sbpipe.ko` tao `/dev/sbpipe0` va `/dev/sbpipe1`; moi thiet bi co ring buffer
(`capacity` byte, mac dinh 4096), mutex va wait queue rieng.

## Noi dung
| File | Mo ta |
|------|-------|
| `sbpipe.c`, `Makefile` | driver (bien dich ngoai cay kernel) |
| `test_sbpipe.c` | bo test C (pthreads): T01..T12, stress T14/T15 |
| `run_tests.sh` | chay 15 test (gom T13 kiem tra vong doi module) + kiem tra dmesg + tao log; exit 0 neu tat ca dat |


## Bien dich
    make            # sbpipe.ko + test_sbpipe

## Nap thu cong
    sudo insmod sbpipe.ko                 # hoac: capacity=128
    ls -l /dev/sbpipe*
    echo hello > /dev/sbpipe0 &  cat /dev/sbpipe0
    sudo rmmod sbpipe                     # bi tu choi neu con file mo

Moi test ghi ma test, PASS/FAIL.
Chay `make test` tren host.
Ma thoat 0 khi tat ca dat. Bat ky dong BUG/WARNING/Oops trong dmesg lam test that bai.
