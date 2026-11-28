#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "buf.h"
#include "serial.h"
#include "vm.h"

/*
 * Mini Remus: the primary checkpoints every interval_ms to a backup
 * process over a UNIX socket. Epoch 0 sends all of RAM; later epochs send only pages
 * from KVM's dirty log, plus the full vmstate. Guest console output produced during
 * an epoch is held until the backup acknowledges that epoch's checkpoint.
 *
 * Not replicated: virtio-blk (its disk writes and its DMA into guest RAM are not in
 * the dirty log), so a primary with a disk is refused.
 */
struct remus_hooks {
	void (*pause)(void);  /* all vCPUs out of KVM_RUN */
	void (*resume)(void);
	bool (*vmstate)(struct sbuf *b);
};

void remus_start_primary(struct vm *vm, struct serial *com1, const char *sock,
			 int interval_ms, const struct remus_hooks *h);

/*
 * Backup: accept the primary, apply committed checkpoints into dir (mem.bin +
 * vmstate.bin) until the connection drops. Returns the number of committed epochs;
 * the caller then restores from dir.
 */
uint64_t remus_run_backup(const char *sock, const char *dir);
