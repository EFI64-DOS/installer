#pragma once
// Setup is single-threaded. One ordered write set spans all Linux partitions.
int LinuxProbe(unsigned disk, unsigned start, unsigned sectors, int *grub);
int LinuxStage(unsigned disk, unsigned start, unsigned sectors, unsigned target, const char *entry);
int LinuxCommit(unsigned disk, int growing);
void LinuxDiscard(void);
