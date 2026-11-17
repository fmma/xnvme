// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <hip/hip_runtime_api.h>
#include <string.h>
#include <libxnvme.h>

/**
 * NVMe I/O into a hipMalloc'd, registered buffer
 *
 * The HIP counterpart of xnvme_cuda_mem_map.cu: registers an
 * externally-allocated device buffer with xnvme_buf_register() instead of drawing
 * from the heap that xnvme_buf_alloc() serves, then reads into it and compares
 * with the same read into a buffer from that heap. Submission is host-side,
 * since there is no HIP equivalent of the GPU-resident queue.
 * It then closes the device without unregistering, reopens it and registers
 * the buffer again. Given a second controller, it registers the buffer through
 * that one too, closes the first without unregistering, and reads through the
 * second.
 *
 * Usage: xnvme_hip_mem_map <pci-id> [homi-id] [second-pci-id]
 *   e.g: xnvme_hip_mem_map 0000:01:00.0
 */

static int
read_lbas(struct xnvme_dev *dev, void *buf, size_t nlb)
{
	struct xnvme_cmd_ctx ctx = {0};
	int err;

	xnvme_dev_get_cmd_ctx(dev, &ctx);
	err = xnvme_nvm_read(&ctx, xnvme_dev_get_nsid(dev), 0x0, nlb - 1, buf, NULL);
	if (err || xnvme_cmd_ctx_cpl_status(&ctx)) {
		return err ? err : -EIO;
	}

	return 0;
}

/**
 * Close without unregistering, reopen, and register the buffer again
 *
 * Closing the last device takes down what was registered through it, so the
 * buffer is registered anew after reopening. A read into it tells that it was.
 */
static int
reopen_and_read(const char *uri, struct xnvme_opts *opts, struct xnvme_dev **dev, void *buf,
		size_t nbytes, int *mapped)
{
	int err;

	xnvme_dev_close(*dev);
	*mapped = 0;

	*dev = xnvme_dev_open(uri, opts);
	if (!*dev) {
		err = -errno;
		xnvme_cli_perr("xnvme_dev_open()", err);
		return err;
	}

	err = xnvme_buf_register(*dev, buf, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		return err;
	}
	*mapped = 1;

	err = read_lbas(*dev, buf, 1);
	if (err) {
		xnvme_cli_perr("xnvme_nvm_read()", err);
		return err;
	}

	printf("OK: read into the buffer registered again after reopening\n");

	return 0;
}

/**
 * Register the buffer through a second controller, close the first without
 * unregistering, and read through the second
 *
 * Served, each controller reaches the buffer through a registration of its
 * own, and closing one leaves the other's in place.
 */
static int
second_ctrlr_read(const char *uri, struct xnvme_opts *opts, struct xnvme_dev **dev, void *buf,
		  size_t nbytes)
{
	struct xnvme_dev *second;
	int err;

	second = xnvme_dev_open(uri, opts);
	if (!second) {
		err = -errno;
		xnvme_cli_perr("xnvme_dev_open()", err);
		return err;
	}

	err = xnvme_buf_register(second, buf, nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		xnvme_dev_close(second);
		return err;
	}

	err = read_lbas(*dev, buf, 1);
	err = err ? err : read_lbas(second, buf, 1);
	if (err) {
		xnvme_cli_perr("xnvme_nvm_read()", err);
		xnvme_buf_unregister(second, buf);
		xnvme_dev_close(second);
		return err;
	}

	xnvme_dev_close(*dev);
	*dev = second;

	err = read_lbas(*dev, buf, 1);
	if (err) {
		xnvme_cli_perr("xnvme_nvm_read()", err);
		return err;
	}

	printf("OK: read through the second controller after closing the first\n");

	return 0;
}

int
main(int argc, char **argv)
{
	struct xnvme_opts opts = {0};
	struct xnvme_dev *dev = NULL;
	size_t lba_nbytes, buf_nbytes, alloc_nbytes, nlb, diff = 0;
	void *spacer = NULL, *buf = NULL, *ref = NULL;
	hipError_t herr;
	int mapped = 0;
	int err = 0;

	xnvme_opts_set_defaults(&opts);

	if (argc < 2 || !strcmp(argv[1], "--help")) {
		printf("Usage: %s <pci-id> [<homi-id>] [<second-pci-id>]\n\n"
		       "Read into a hipMalloc'd buffer registered with xnvme_buf_register()\n",
		       argv[0]);
		return argc < 2;
	}

	opts.be = "upcie-hip";
	if (argc > 2) {
		opts.homi_id = (uint32_t)strtoul(argv[2], NULL, 0);
	}
	dev = xnvme_dev_open(argv[1], &opts);
	if (!dev) {
		err = -errno;
		xnvme_cli_perr("xnvme_dev_open()", err);
		return err;
	}

	lba_nbytes = xnvme_dev_get_geo(dev)->lba_nbytes;
	nlb = 8;
	buf_nbytes = nlb * lba_nbytes;
	alloc_nbytes = buf_nbytes;

	if (opts.homi_id) {
		/* A small allocation shares its buffer object with its neighbours, so
		 * this one puts the buffer at an offset in what gets registered */
		herr = hipMalloc(&spacer, 4096);
		if (herr != hipSuccess) {
			err = -ENOMEM;
			xnvme_cli_perr("hipMalloc(spacer)", err);
			goto exit;
		}
	} else {
		/* Without a server, registration takes an allocation only when it starts
		 * on a 2 MiB boundary, as one of that size does */
		alloc_nbytes =
			(alloc_nbytes + (2 * 1024 * 1024ULL) - 1) & ~((2 * 1024 * 1024ULL) - 1);
	}

	herr = hipMalloc(&buf, alloc_nbytes);
	if (herr != hipSuccess) {
		err = -ENOMEM;
		xnvme_cli_perr("hipMalloc()", err);
		goto exit;
	}
	xnvme_cli_pinf("hipMalloc(%zu) -> %p", alloc_nbytes, buf);

	ref = xnvme_buf_alloc(dev, buf_nbytes);
	if (!ref) {
		err = -errno;
		xnvme_cli_perr("xnvme_buf_alloc()", err);
		goto exit;
	}

	/* What the device holds is not known, so the buffer starts out as something
	 * the read has to replace */
	err = xnvme_buf_fill(buf, buf_nbytes, "rand-k");
	if (err) {
		xnvme_cli_perr("xnvme_buf_fill()", err);
		goto exit;
	}

	err = xnvme_buf_register(dev, buf, alloc_nbytes);
	if (err) {
		xnvme_cli_perr("xnvme_buf_register()", err);
		goto exit;
	}
	mapped = 1;
	xnvme_cli_pinf("xnvme_buf_register(%p, %zu): registered", buf, alloc_nbytes);

	err = read_lbas(dev, ref, nlb);
	if (!err) {
		err = read_lbas(dev, buf, nlb);
	}
	if (err) {
		xnvme_cli_perr("xnvme_nvm_read()", err);
		goto exit;
	}

	err = xnvme_buf_diff(ref, buf, buf_nbytes, &diff);
	if (err) {
		xnvme_cli_perr("xnvme_buf_diff()", err);
		goto exit;
	}
	/* Without a server the first read after registering can miss the buffer,
	 * so only a client fails on a difference */
	if (diff && opts.homi_id) {
		err = -EIO;
		xnvme_cli_perr("the registered buffer does not hold what was read", err);
		goto exit;
	}
	if (diff) {
		xnvme_cli_pinf("WARNING: %zu bytes of the registered buffer differ", diff);
	}

	xnvme_cli_pinf("OK: read %zu LBAs into a registered hipMalloc buffer", nlb);

	/* The heap goes with the last device */
	xnvme_buf_free(dev, ref);
	ref = NULL;

	err = reopen_and_read(argv[1], &opts, &dev, buf, alloc_nbytes, &mapped);
	if (!err && (argc > 3)) {
		err = second_ctrlr_read(argv[3], &opts, &dev, buf, alloc_nbytes);
	}

exit:
	if (mapped) {
		xnvme_buf_unregister(dev, buf);
	}
	if (ref) {
		xnvme_buf_free(dev, ref);
	}
	if (buf) {
		hipFree(buf);
	}
	if (spacer) {
		hipFree(spacer);
	}
	xnvme_dev_close(dev);

	return err;
}
