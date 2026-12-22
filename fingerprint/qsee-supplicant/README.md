qsee-supplicant: QSEE listener services (FS, GPFS) over the upstream QSEECOM
driver, by Dawid WrÃ³bel (github.com/wrobelda/qsee-supplicant @36e06680,
BSD-2-Clause, see LICENSE).

Changes for the RMX3371: FS stat commands (FSTAT/LSTAT/TESTDIR, layouts from
Qualcomm MinkIPC fs_msg.h), GPFS chunks up to the shared buffer size (fix by
Timo from Dawid's package), request tracing (QS_TRACE=1), and --seed SRC REL
to give the TA its own copy of read-only files.
