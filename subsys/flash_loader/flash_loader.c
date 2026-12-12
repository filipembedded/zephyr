/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Flash loader: programs the flash device with the ext-nor0 alias, as the
 * devicetree describes it, on behalf of a host. The host accesses a mailbox
 * in RAM through a debug probe and a GDB server, and keeps a hardware
 * breakpoint on flash_loader_ready(): each time the CPU stops there, the
 * previous command is done and the host can place the next one.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define FLASH_NODE DT_ALIAS(ext_nor0)

#if !DT_NODE_HAS_STATUS_OKAY(FLASH_NODE)
#error "The flash loader needs an enabled flash device with the ext-nor0 alias"
#endif

#define CTRL_NODE DT_PARENT(FLASH_NODE)

/* Start of the memory-mapped window of the controller, 0 if it has none */
#if DT_REG_HAS_IDX(CTRL_NODE, 1)
#define MM_BASE DT_REG_ADDR_BY_IDX(CTRL_NODE, 1)
#else
#define MM_BASE 0
#endif

#define LOADER_MAGIC    0x52444c5aU /* "ZLDR" */
#define LOADER_VERSION  1U
#define LOADER_BUF_SIZE CONFIG_FLASH_LOADER_BUF_SIZE

/* Chunk size for reading the flash when computing a CRC */
#define LOADER_CRC_CHUNK KB(4)

enum loader_cmd {
	LOADER_CMD_NONE = 0,
	LOADER_CMD_INFO = 1,
	LOADER_CMD_ERASE = 2,  /* erase len bytes at addr */
	LOADER_CMD_WRITE = 3,  /* write len bytes from buf to addr */
	LOADER_CMD_READ = 4,   /* read len bytes at addr into buf */
	LOADER_CMD_CRC = 5,    /* CRC-32 (IEEE) of len bytes at addr, into crc */
	LOADER_CMD_FINISH = 6, /* put the flash chip back into its power-on state */
};

/*
 * Layout shared with the host, which reads the header with the struct
 * format "<4Ii11I": 32-bit fields only, and the data buffer after a fixed
 * 64-byte header.
 */
struct loader_mailbox {
	uint32_t magic;
	uint32_t version;
	uint32_t buf_size;
	uint32_t cmd;         /* set by the host, cleared by the loader */
	int32_t status;       /* result of the last command, 0 or -errno */
	uint32_t addr;        /* command arguments */
	uint32_t len;
	uint32_t crc;
	uint32_t flash_ready; /* flash information */
	uint32_t flash_size;
	uint32_t erase_block;
	uint32_t write_block;
	uint32_t mm_base;
	uint32_t jedec_id;    /* bytes 0 to 2, 0 if unknown */
	uint32_t cmd_count;   /* incremented after each command */
	uint32_t reserved;
	uint8_t buf[LOADER_BUF_SIZE];
};

BUILD_ASSERT(offsetof(struct loader_mailbox, buf) == 64);

struct loader_mailbox flash_loader_mailbox;

void flash_loader_ready(void);

/* The host keeps a hardware breakpoint on this function */
__noinline void flash_loader_ready(void)
{
	__asm__ volatile("" ::: "memory");
}

static int cmd_info(volatile struct loader_mailbox *mb, const struct device *flash)
{
	const struct flash_parameters *params;
	struct flash_pages_info page;
	uint64_t size;
	int rc;

	rc = flash_get_size(flash, &size);
	if (rc < 0) {
		return rc;
	}
	mb->flash_size = (uint32_t)size;

	params = flash_get_parameters(flash);
	mb->write_block = params->write_block_size;

	rc = flash_get_page_info_by_offs(flash, 0, &page);
	if (rc < 0) {
		return rc;
	}
	mb->erase_block = page.size;

	mb->jedec_id = 0U;
#if defined(CONFIG_FLASH_JESD216_API)
	uint8_t id[3];

	rc = flash_read_jedec_id(flash, id);
	if (rc == 0) {
		mb->jedec_id = id[0] | (id[1] << 8) | (id[2] << 16);
	} else if (rc != -ENOTSUP) {
		return rc;
	}
#endif

	return 0;
}

static int cmd_write(volatile struct loader_mailbox *mb, const struct device *flash)
{
	if (mb->len > LOADER_BUF_SIZE) {
		return -EINVAL;
	}

	return flash_write(flash, mb->addr, flash_loader_mailbox.buf, mb->len);
}

static int cmd_read(volatile struct loader_mailbox *mb, const struct device *flash)
{
	if (mb->len > LOADER_BUF_SIZE) {
		return -EINVAL;
	}

	return flash_read(flash, mb->addr, flash_loader_mailbox.buf, mb->len);
}

static int cmd_crc(volatile struct loader_mailbox *mb, const struct device *flash)
{
	static uint8_t chunk[LOADER_CRC_CHUNK];
	uint32_t addr = mb->addr;
	uint32_t left = mb->len;
	uint32_t crc = 0U;

	while (left > 0U) {
		size_t n = MIN(left, sizeof(chunk));
		int rc = flash_read(flash, addr, chunk, n);

		if (rc < 0) {
			return rc;
		}

		crc = crc32_ieee_update(crc, chunk, n);
		addr += n;
		left -= n;
	}

	mb->crc = crc;

	return 0;
}

/*
 * Reset the flash chip, so that the software that runs next finds it in its
 * power-on state, as after a power cycle. The driver does not set the chip up
 * again, so the flash cannot be used any more in this session.
 */
static int cmd_finish(const struct device *flash, bool *finished)
{
	int rc;

	rc = flash_ex_op(flash, FLASH_EX_OP_RESET, 0, NULL);
	if (rc == 0) {
		*finished = true;
	}

	return rc;
}

static int run_cmd(volatile struct loader_mailbox *mb, const struct device *flash, uint32_t cmd)
{
	static bool finished;
	int rc;

	/*
	 * With zephyr,deferred-init the flash chip is left alone until the first
	 * command. device_init() returns -EALREADY for a device that is already
	 * initialized, at boot or by an earlier command.
	 */
	rc = device_init(flash);
	mb->flash_ready = device_is_ready(flash) ? 1U : 0U;
	if ((rc != 0) && (rc != -EALREADY)) {
		return rc;
	}

	if (mb->flash_ready == 0U) {
		return -ENODEV;
	}

	if (finished) {
		return -ESHUTDOWN;
	}

	switch (cmd) {
	case LOADER_CMD_INFO:
		return cmd_info(mb, flash);
	case LOADER_CMD_ERASE:
		return flash_erase(flash, mb->addr, mb->len);
	case LOADER_CMD_WRITE:
		return cmd_write(mb, flash);
	case LOADER_CMD_READ:
		return cmd_read(mb, flash);
	case LOADER_CMD_CRC:
		return cmd_crc(mb, flash);
	case LOADER_CMD_FINISH:
		return cmd_finish(flash, &finished);
	default:
		return -ENOTSUP;
	}
}

static void loader_thread(void *p1, void *p2, void *p3)
{
	const struct device *flash = DEVICE_DT_GET(FLASH_NODE);
	volatile struct loader_mailbox *mb = &flash_loader_mailbox;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	mb->version = LOADER_VERSION;
	mb->buf_size = LOADER_BUF_SIZE;
	mb->mm_base = MM_BASE;
	mb->flash_ready = device_is_ready(flash) ? 1U : 0U;
	mb->status = 0;
	mb->cmd = LOADER_CMD_NONE;
	/* Last, so that the host sees a valid mailbox only once it is set up */
	mb->magic = LOADER_MAGIC;

	printk("flash_loader: %s ready %u, mailbox at %p\n", flash->name, mb->flash_ready,
	       (void *)&flash_loader_mailbox);

	for (;;) {
		uint32_t cmd;

		flash_loader_ready();

		cmd = mb->cmd;
		if (cmd == LOADER_CMD_NONE) {
			continue;
		}
		mb->cmd = LOADER_CMD_NONE;
		mb->status = run_cmd(mb, flash, cmd);
		mb->cmd_count++;
	}
}

K_THREAD_DEFINE(flash_loader, CONFIG_FLASH_LOADER_STACK_SIZE, loader_thread, NULL, NULL, NULL,
		K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
