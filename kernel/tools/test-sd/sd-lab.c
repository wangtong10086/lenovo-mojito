// SPDX-License-Identifier: GPL-2.0-only
// Test only. Synthetic, read-only UHS host on QEMU virt. No device tree binding.
#include <linux/device.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/sd.h>
#include <linux/mmc/sdio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>

enum scenario {
	CLEAN, ONCE, TWICE, PERSIST, REMOVED, UNKNOWN, NO_CD, FIXED, SLOW,
	TIMEOUT, NO_CMD48, EIO_AFTER_CRC,
	RESTART_ONCE, LOWER, RESTART_LOWER, LEGACY, RESTART_STUCK,
	GONE_TUNE, UNKNOWN_TUNE, NO_CD_TUNE, FIXED_TUNE, ERR_TUNE, MIXED,
	PM_NORMAL, PM_RESTART, PM_LOWER, PM_LEGACY, PM_REPLACED,
	PM_REMOVED, PM_PERSIST, PM_RECOVER, PM_NO_HS, PM_ERROR,
	RAMP, RAMP_POWER_CAPS, RAMP_REMOVED, RAMP_CRC,
	PM_RAMP, PM_RAMP_POWER_CAPS, PM_RAMP_REMOVED, PM_RAMP_CID,
	PM_RAMP_RECOVER, PM_RAMP_NO_HS, RAMP_ERROR, RAMP_STUCK,
	PM_RAMP_ERROR, PM_RAMP_STUCK, RAMP_NEG_CD, PM_RAMP_NEG_CD,
	RAMP_NO_HS, RAMP_POST_ERROR,
	POST_TIMEOUT, POST_STUCK, POST_REMOVED, POST_NEG_CD, POST_CID,
	POST_COMMAND, POST_EXTENSION, POST_TIMEOUT_CRC, POST_CRC_TIMEOUT,
	POST_LOWER, POST_IO, POST_BOTH, POST_RESTART, SCENARIOS,
};

/*
 * Model only the command issued during output tuning. The virtual card
 * has no SDIO function. Independent successful replies are controls for
 * the retry count; a separate test propagates the actual timeout.
 */
enum probe_policy {
	NO_PROBE, PROBE_TIMEOUT, PROBE_OK, PROBE_THIRD, PROBE_FATAL,
	PROBE_ALTERNATE,
};

static const struct {
	enum scenario test;
	enum probe_policy policy;
} with_probe[] = {
	{ CLEAN, PROBE_TIMEOUT }, { CLEAN, PROBE_OK },
	{ CLEAN, PROBE_THIRD }, { CLEAN, PROBE_FATAL },
	{ ONCE, PROBE_TIMEOUT }, { TIMEOUT, PROBE_TIMEOUT },
	{ LOWER, PROBE_TIMEOUT }, { PM_NORMAL, PROBE_ALTERNATE },
	{ PM_RECOVER, PROBE_TIMEOUT }, { PM_REPLACED, PROBE_TIMEOUT },
	{ PM_RAMP_RECOVER, PROBE_TIMEOUT }, { RAMP_POST_ERROR, PROBE_TIMEOUT },
	{ PM_ERROR, PROBE_TIMEOUT }, { RAMP_NEG_CD, PROBE_TIMEOUT },
	{ POST_TIMEOUT, PROBE_TIMEOUT }, { POST_STUCK, PROBE_TIMEOUT },
	{ POST_CID, PROBE_TIMEOUT }, { POST_LOWER, PROBE_TIMEOUT },
	{ POST_EXTENSION, PROBE_TIMEOUT }, { POST_COMMAND, PROBE_TIMEOUT },
	{ POST_RESTART, PROBE_TIMEOUT },
};

struct lab {
	enum scenario test;
	enum probe_policy policy;
	unsigned int probes, attempts, timeouts, attempt;
	bool probing;
	unsigned int reads, powerups, tunes, writes, bad;
	unsigned int cids, n104, n50, selects, wakes;
	bool busy, powered;
};

static bool lab_has_pm(enum scenario test)
{
	return (test >= PM_NORMAL && test <= PM_ERROR) ||
	       (test >= PM_RAMP && test <= PM_RAMP_NO_HS) ||
	       test == PM_RAMP_ERROR || test == PM_RAMP_STUCK ||
	       test == PM_RAMP_NEG_CD;
}

static void lab_ios(struct mmc_host *host, struct mmc_ios *ios)
{
	struct lab *s = mmc_priv(host);

	if (ios->power_mode == MMC_POWER_OFF)
		s->powered = false;
	else if (ios->power_mode == MMC_POWER_UP && !s->powered) {
		s->powered = true;
		s->powerups++;
		if (s->test == RAMP_POWER_CAPS || s->test == PM_RAMP_POWER_CAPS)
			host->caps |= MMC_CAP_UHS;
	}
}

static int lab_detect(struct mmc_host *host)
{
	struct lab *s = mmc_priv(host);

	if ((s->test == RAMP_REMOVED && s->tunes == 3) ||
	    (s->test == PM_RAMP_REMOVED && s->tunes == 4))
		return 0;
	if ((s->test == RAMP_NEG_CD && s->tunes == 3) ||
	    (s->test == PM_RAMP_NEG_CD && s->tunes == 4))
		return -EIO;
	if ((s->tunes && s->test == GONE_TUNE) ||
	    (s->tunes > 1 && s->test == PM_REMOVED))
		return 0;
	if (s->tunes && s->test == UNKNOWN_TUNE)
		return -EIO;
	if (s->reads && (s->test == REMOVED || s->test == POST_REMOVED))
		return 0;
	if (s->reads && (s->test == UNKNOWN || s->test == POST_NEG_CD))
		return -EIO;
	return 1;
}

static int lab_ro(struct mmc_host *host)
{
	return 1;
}

static int lab_busy(struct mmc_host *host)
{
	return ((struct lab *)mmc_priv(host))->busy;
}

static int lab_switch(struct mmc_host *host, struct mmc_ios *ios)
{
	((struct lab *)mmc_priv(host))->busy = false;
	return 0;
}

/* Some hosts restore their full capability mask in init_card(). */
static void lab_init_card(struct mmc_host *host, struct mmc_card *card)
{
	struct lab *s = mmc_priv(host);

	if (s->test >= RESTART_ONCE)
		host->caps |= MMC_CAP_UHS;
}

/* Reproduce a restart, a lower UHS mode, then withdrawal of all UHS. */
static int lab_ramp(struct mmc_host *host, struct lab *s)
{
	unsigned int step = s->tunes - lab_has_pm(s->test);

	if (s->test == PM_RAMP_RECOVER && s->wakes > 1)
		return 0;
	if (s->test == RAMP_CRC) {
		if (!s->reads)
			return 0;
		step--;
	}
	if (step == 1)
		return 1;
	if (step == 2) {
		host->caps &= ~(MMC_CAP_UHS_SDR104 | MMC_CAP_UHS_DDR50);
		return 1;
	}
	if (step != 3 || host->ios.timing != MMC_TIMING_UHS_SDR50)
		s->bad++;
	if (s->test != RAMP_STUCK && s->test != PM_RAMP_STUCK)
		host->caps &= ~MMC_CAP_UHS;
	return s->test == RAMP_ERROR || s->test == PM_RAMP_ERROR ? -EIO : 1;
}

static int lab_output_probe(struct mmc_host *host, struct lab *s)
{
	struct mmc_command cmd = {
		.opcode = SD_IO_SEND_OP_COND,
		.flags = MMC_RSP_SPI_R4 | MMC_RSP_R4 | MMC_CMD_BCR,
	};
	int err, expected;

	if (s->policy == PROBE_ALTERNATE && !(s->wakes & 1))
		return 0;
	s->probes++;
	s->attempt = 0;
	s->probing = true;
	err = mmc_wait_for_cmd(host, &cmd, 3);
	s->probing = false;
	expected = s->policy == PROBE_OK || s->policy == PROBE_THIRD ?
			0 : -ETIMEDOUT;
	if (err != expected)
		s->bad++;
	/* Only the separate fatal control treats CMD5 as a tuning failure. */
	return s->policy == PROBE_FATAL ? err : 0;
}

static int lab_tune(struct mmc_host *host, u32 opcode)
{
	struct lab *s = mmc_priv(host);

	s->tunes++;
	if (opcode != MMC_SEND_TUNING_BLOCK)
		s->bad++;
	switch (host->ios.timing) {
	case MMC_TIMING_UHS_SDR104:
		s->n104++;
		break;
	case MMC_TIMING_UHS_SDR50:
		s->n50++;
		break;
	default:
		s->bad++;
	}
	if (s->policy != NO_PROBE) {
		int err = lab_output_probe(host, s);

		if (err)
			return err;
	}
	if (s->test < RESTART_ONCE || (lab_has_pm(s->test) && !s->wakes))
		return 0;
	if (s->test >= POST_TIMEOUT) {
		if (s->test == POST_LOWER && s->tunes == 1)
			host->caps &= ~(MMC_CAP_UHS_SDR104 | MMC_CAP_UHS_DDR50);
		return s->tunes == 1 || (s->test == POST_RESTART && s->tunes == 3);
	}
	if (s->test >= RAMP)
		return lab_ramp(host, s);
	switch (s->test) {
	case PM_NORMAL:
		return 0;
	case ERR_TUNE:
	case PM_ERROR:
		return -EIO;
	case PM_PERSIST:
	case RESTART_STUCK:
		return 1;
	case RESTART_ONCE:
		return s->tunes == 1;
	case PM_RESTART:
	case PM_REPLACED:
	case PM_REMOVED:
		return s->tunes == 2;
	case LEGACY:
	case PM_LEGACY:
	case PM_NO_HS:
		host->caps &= ~MMC_CAP_UHS;
		return 1;
	case RESTART_LOWER:
		if (s->tunes == 1)
			return 1;
		break;
	case PM_RECOVER:
		if (s->wakes > 1)
			return 0;
		break;
	default:
		break;
	}
	if (host->ios.timing == MMC_TIMING_UHS_SDR50)
		return 0;
	host->caps &= ~(MMC_CAP_UHS_SDR104 | MMC_CAP_UHS_DDR50);
	return 1;
}

static int lab_cmd48(struct lab *s)
{
	s->reads++;
	if (s->test >= POST_TIMEOUT) {
		if (s->test == POST_IO)
			return -EIO;
		if (s->test == POST_STUCK)
			return -ETIMEDOUT;
		if (s->test == POST_EXTENSION)
			return s->reads == 1 ? 0 : -ETIMEDOUT;
		if (s->test == POST_CRC_TIMEOUT)
			return s->reads == 1 ? -EILSEQ : -ETIMEDOUT;
		if (s->test == POST_TIMEOUT_CRC && s->reads > 1)
			return -EILSEQ;
		return s->reads == 1 ? -ETIMEDOUT : 0;
	}
	if (s->test == RAMP_CRC && s->reads == 1)
		return -EILSEQ;
	if (s->test == RAMP_POST_ERROR)
		return -ETIMEDOUT;
	if (s->test >= RESTART_ONCE)
		return s->test == MIXED && s->reads == 1 ? -EILSEQ : 0;
	switch (s->test) {
	case CLEAN:
		return 0;
	case ONCE:
		return s->reads == 1 ? -EILSEQ : 0;
	case TWICE:
		return s->reads <= 2 ? -EILSEQ : 0;
	case TIMEOUT:
		return -ETIMEDOUT;
	case EIO_AFTER_CRC:
		return s->reads == 1 ? -EILSEQ : -EIO;
	default:
		return -EILSEQ;
	}
}

static void lab_request(struct mmc_host *host, struct mmc_request *mrq)
{
	struct lab *s = mmc_priv(host);
	struct mmc_command *cmd = mrq->cmd;
	struct mmc_data *data = mrq->data;
	u8 buf[512] = {};
	unsigned int len = data ? data->blksz : 0;

	if (data && (data->flags & MMC_DATA_WRITE)) {
		s->writes++;
		cmd->error = -EROFS;
		goto done;
	}
	if (data && (data->blocks != 1 || !len || len > sizeof(buf))) {
		s->bad++;
		cmd->error = -EINVAL;
		goto done;
	}
	switch (cmd->opcode) {
	case SD_IO_SEND_OP_COND:
		if (!s->probing || data || cmd->arg || cmd->flags != 0x2e1 ||
		    s->attempt >= 4 || cmd->retries != 3 - s->attempt) {
			s->bad++;
			cmd->error = -EINVAL;
			goto done;
		}
		s->attempts++;
		s->attempt++;
		if (s->policy == PROBE_OK ||
		    (s->policy == PROBE_THIRD && s->attempt == 3))
			break;
		s->timeouts++;
		cmd->error = -ETIMEDOUT;
		goto done;
	case MMC_GO_IDLE_STATE:
		break;
	case MMC_SELECT_CARD:
		if (cmd->arg)
			s->selects++;
		break;
	case MMC_APP_CMD:
		cmd->resp[0] = R1_APP_CMD;
		break;
	case SD_SEND_IF_COND:
		cmd->resp[0] = cmd->arg;
		break;
	case SD_APP_OP_COND:
		if (((s->test == RAMP_POWER_CAPS && s->tunes == 3) ||
		     (s->test == PM_RAMP_POWER_CAPS && s->tunes == 4)) &&
		    (cmd->arg & SD_OCR_S18R))
			s->bad++;
		cmd->resp[0] = MMC_CARD_BUSY | SD_OCR_CCS | MMC_VDD_32_33 |
			       (cmd->arg & SD_OCR_S18R);
		break;
	case SD_SWITCH_VOLTAGE:
		s->busy = true;
		break;
	case MMC_ALL_SEND_CID:
		s->cids++;
		cmd->resp[0] = (s->test == PM_REPLACED && s->tunes > 1) ||
			       (s->test == PM_RAMP_CID && s->tunes == 4) ||
			       (s->test == POST_CID && s->reads) ?
			       0x024c4142 : 0x014c4142;
		cmd->resp[1] = 0x54455354;
		break;
	case SD_SEND_RELATIVE_ADDR:
		cmd->resp[0] = 1U << 16;
		break;
	case MMC_SEND_CSD:
		/* Deliberately omit block read support. No disk is exported. */
		cmd->resp[0] = (1U << 30) | 0x32;
		cmd->resp[1] = (CCC_SWITCH | CCC_APP_SPEC) << 20;
		cmd->resp[2] = 0x03ff0000;
		break;
	case SD_APP_SEND_SCR:
		/* SD 4.0, one and four bit data, optional CMD48. */
		buf[0] = 2;
		buf[1] = 5;
		buf[2] = 0x84;
		buf[3] = s->test == NO_CMD48 ? 0 : SD_SCR_CMD48_SUPPORT;
		break;
	case SD_APP_SD_STATUS:
		cmd->resp[0] = R1_READY_FOR_DATA | (R1_STATE_TRAN << 9);
		break;
	case SD_SWITCH:
		if (host->ios.signal_voltage != MMC_SIGNAL_VOLTAGE_180)
			buf[13] = SD_MODE_HIGH_SPEED;
		else
			buf[13] = SD_MODE_UHS_SDR104 | SD_MODE_UHS_SDR12 |
				  SD_MODE_UHS_SDR50 | SD_MODE_UHS_SDR25 |
				  SD_MODE_UHS_DDR50;
		buf[16] = cmd->arg & 0xf;
		break;
	case SD_READ_EXTR_SINGLE:
		if (!data || len != 512 ||
		    cmd->arg != (s->test == POST_EXTENSION && s->reads ? 1023 : 511)) {
			s->bad++;
			cmd->error = -EINVAL;
			goto done;
		}
		data->error = lab_cmd48(s);
		if (s->test == POST_COMMAND || s->test == POST_BOTH) {
			cmd->error = -ETIMEDOUT;
			if (s->test == POST_COMMAND)
				data->error = 0;
			goto done;
		}
		if (data->error)
			goto done;
		buf[2] = 16;
		if (s->test == POST_EXTENSION) {
			/* One PM extension at offset 1. Only that read times out. */
			buf[2] = 64;
			buf[4] = 1;
			buf[16] = 1;
			buf[16 + 42] = 1;
			buf[16 + 44] = 1;
		}
		break;
	default:
		pr_err("SD_LAB unexpected opcode %u\n", cmd->opcode);
		s->bad++;
		cmd->error = -EOPNOTSUPP;
		goto done;
	}
	if (data) {
		data->bytes_xfered = sg_copy_from_buffer(data->sg, data->sg_len, buf, len);
		if (data->bytes_xfered != len) {
			s->bad++;
			data->error = -EIO;
		}
	}
done:
	mmc_request_done(host, mrq);
}

static const struct mmc_host_ops lab_ops = {
	.request = lab_request,
	.set_ios = lab_ios,
	.get_cd = lab_detect,
	.init_card = lab_init_card,
	.get_ro = lab_ro,
	.card_busy = lab_busy,
	.start_signal_voltage_switch = lab_switch,
	.execute_tuning = lab_tune,
};

/* No block class, so the normal block driver has not enabled runtime PM. */
static int lab_resume(struct mmc_host *host, struct lab *s)
{
	struct device *dev = &host->card->dev;
	int err;

	if (pm_runtime_enabled(dev) || dev->driver)
		return -EBUSY;
	err = pm_runtime_set_active(dev);
	if (err)
		return err;
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);
	err = pm_runtime_put_sync_suspend(dev);
	if (err < 0 || s->powered) {
		err = -EIO;
		goto done;
	}
	s->wakes++;
	err = pm_runtime_resume_and_get(dev);
	if (err >= 0)
		pm_runtime_put_noidle(dev);
done:
	pm_runtime_disable(dev);
	return err;
}

static int run_case(struct device *dev, enum scenario test,
		    enum probe_policy policy)
{
	struct mmc_host_ops ops = lab_ops;
	struct mmc_host *host;
	struct lab *s;
	int err;

	host = mmc_alloc_host(sizeof(*s), dev);
	if (!host)
		return -ENOMEM;
	s = mmc_priv(host);
	s->test = test;
	s->policy = policy;
	if (test == NO_CD || test == NO_CD_TUNE)
		ops.get_cd = NULL;
	host->ops = &ops;
	host->caps = MMC_CAP_4_BIT_DATA;
	if (test == FIXED || test == FIXED_TUNE)
		host->caps |= MMC_CAP_NONREMOVABLE;
	if (test != SLOW)
		host->caps |= MMC_CAP_UHS_SDR104;
	if (test >= RESTART_ONCE)
		host->caps |= MMC_CAP_UHS;
	if (test >= RESTART_ONCE && test != PM_NO_HS &&
	    test != PM_RAMP_NO_HS && test != RAMP_NO_HS)
		host->caps |= MMC_CAP_SD_HIGHSPEED;
	if (lab_has_pm(test))
		host->caps |= MMC_CAP_AGGRESSIVE_PM;
	host->caps2 = MMC_CAP2_NO_SDIO | MMC_CAP2_NO_MMC;
	host->ocr_avail = MMC_VDD_32_33;
	host->f_min = 400000;
	host->f_max = 208000000;
	err = mmc_add_host(host);
	if (!err) {
		flush_delayed_work(&host->detect);
		if (lab_has_pm(test) && host->card) {
			err = lab_resume(host, s);
			while (!err && policy == PROBE_ALTERNATE && s->wakes < 5)
				err = lab_resume(host, s);
			if (!err && (test == PM_RECOVER || test == PM_RAMP_RECOVER))
				err = lab_resume(host, s);
		}
		if (test >= RESTART_ONCE)
			pr_info("SD_LAB detail=%d cids=%u selects=%u sdr104=%u sdr50=%u wakes=%u timing=%u pm=%d\n",
				test, s->cids, s->selects, s->n104, s->n50,
				s->wakes, host->ios.timing, err);
		pr_info("SD_LAB case=%d reads=%u powerups=%u tune=%u attached=%d sdr104=%d writes=%u bad=%u\n",
			test, s->reads, s->powerups, s->tunes, !!host->card,
			host->ios.timing == MMC_TIMING_UHS_SDR104, s->writes, s->bad);
		if (policy != NO_PROBE)
			pr_info("SD_LAB probe=%u policy=%u calls=%u attempts=%u timeouts=%u\n",
				test, policy, s->probes, s->attempts, s->timeouts);
		mmc_remove_host(host);
	}
	mmc_free_host(host);
	return err;
}

static int __init test_sd_init(void)
{
	struct device *dev;
	int err = 0, i;

	if (!of_device_is_compatible(of_root, "linux,dummy-virt"))
		return -ENODEV;
	dev = root_device_register("qemu-sd-lab");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	for (i = 0; i < SCENARIOS && !err; i++)
		err = run_case(dev, i, NO_PROBE);
	pr_info("SD_LAB_PROBES\n");
	for (i = 0; i < ARRAY_SIZE(with_probe) && !err; i++)
		err = run_case(dev, with_probe[i].test, with_probe[i].policy);
	root_device_unregister(dev);
	return err;
}

module_init(test_sd_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QEMU-only virtual MMC host for SD attach tests");
