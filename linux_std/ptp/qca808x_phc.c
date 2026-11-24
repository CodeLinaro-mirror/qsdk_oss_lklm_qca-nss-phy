/*
 * Copyright (c) 2018, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2025 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/if_vlan.h>
#include <linux/ktime.h>
#include <linux/net_tstamp.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/ptp_classify.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/time64.h>

#include "../qca81xx/qca81xx.h"
#include "../qce1204/qce1204.h"
#include "qca808x_phc.h"

#define QCA8081_PHY_ID				0x004dd101
#define QCA8084_PHY_ID				0x004dd180
#define QCA8111_PHY_ID				0x004dd1c0
#define QCE1204_PHY_ID				0x004dd190
#define IPQ52XX_PHY_ID				0x004dd120
#define QEP11XXX_PHY_ID				0x004dd110

#define QCA808X_DEBUG_ADDR			0x1d
#define QCA808X_DEBUG_DATA			0x1e

#define QCA808X_DEBUG_ANA_CLOCK_CTRL_REG	0x3e80
#define QCA808X_ANALOG_PHY_SYNCE_CLOCK_EN	0x20

#define QCA808X_MMD7_CLOCK_CTRL_REG		0x8072
#define QCA808X_DIGITAL_PHY_SYNCE_CLOCK_EN	BIT(0)
#define QCA808X_SYNCE_CLK_SEL_EN		BIT(1)

#define QCA808X_PTP_EMBEDDED_MODE		0xa

#define QCA808X_PTP_INCVAL_SYNC_MODE		0x8
#define QCA808X_PTP_TICK_RATE_125M		8
#define QCA808X_PTP_TICK_RATE_200M		5

#define QCA808X_MMD3_RTC_EXT_CONF		0x8100
#define QCA808X_RTC_EXT_INCVAL_SYNC_MODE	BIT(3)

#define QCA81XX_DBG_PORT31			0x1f
#define QCA81XX_1588_EN				BIT(1)

#define QCA808X_PIN_WORK_TIMEOUT		(HZ / 4)

/* PPS_OUT is muxed to its PPS function QCA808X_PPSOUT_MUX_DELAY_MS after the
 * INT_PPS_OUT positive edge, i.e. after the high phase of the hardware PPS and
 * well before its next edge.
 */
#define QCA808X_PPSOUT_POLL_US			10000
#define QCA808X_PPSOUT_EDGE_TIMEOUT_MS		1100
#define QCA808X_PPSOUT_MUX_DELAY_MS		600

/* PTP_CLK_REQ_PPS: the PHC is sampled QCA808X_PPS_LATE_NS after its second
 * boundary, reached by a delayed work QCA808X_PPS_EARLY_NS before it plus a
 * fine sleep. A sample later than QCA808X_PPS_MAX_NS after the boundary is
 * dropped, as phc2sys rejects a PPS event read 10 ms after the PHC second.
 */
#define QCA808X_PPS_EARLY_NS			(30 * NSEC_PER_MSEC)
#define QCA808X_PPS_LATE_NS			(500 * NSEC_PER_USEC)
#define QCA808X_PPS_MAX_NS			(5 * NSEC_PER_MSEC)

/* AFE ADC has the different clock frequency supplied on the different
 * link speed.
 *
 * link_speed	clock_freq	divider		PTP reference clock
 * 10G		800 MHZ		4		200 MHZ
 * 5G		400 MHZ		2		200 MHZ
 * 2.5G		200 MHZ		1		200 MHZ
 * 10/100/1000M	125 MHZ		1		125 MHZ
 */
#define QCA81XX_MMD1_SYNCE_CLK_CTRL		0x2000
#define QCA81XX_SYNCE_CLK_SEL			GENMASK(6, 0)
#define QCA81XX_SYNCE_SEL_AFE_ADC_CLK_0		0x10
#define QCA81XX_SYNCE_SEL_AFE_ADC_CLK_1		0x12
#define QCA81XX_SYNCE_SEL_AFE_PLL_CLK		0x40
#define QCA81XX_SYNCE_CLK_DISABLE		BIT(7)
#define QCA81XX_SYNCE_CLK_DIV			GENMASK(10, 8)

#define QCA808X_PTP_MAIN_CONFIG			0x8012
#define QCA808X_PTP_CLK_MODE			GENMASK(2, 1)
#define QCA808X_PTP_CLK_MODE_OC_TWO_STEP	0
#define QCA808X_PTP_CLK_MODE_OC_ONE_STEP	1
#define QCA808X_PTP_CLK_MODE_TC_TWO_STEP	2
#define QCA808X_PTP_CLK_MODE_TC_ONE_STEP	3
#define QCA808X_PTP_CLK_MODE_ONE_STEP		BIT(1)
#define QCA808X_PTP_CLK_MODE_TC_MODE		BIT(2)
#define QCA808X_PTP_BYPASS			BIT(3)
#define QCA808X_PTP_TIMESTAMP_ATTACH_EN		BIT(4)
#define QCA808X_WOL_EN				BIT(5)
#define QCA808X_PTP_RTC_SEL_SYNCE		BIT(7)
#define QCA808X_DISABLE_1588_PHY		BIT(8)
#define QCA808X_IPV6_EMBED_FORCE_CHECKSUM_ZERO	BIT(11)

#define QCA808X_PTP_MISC_CONFIG			0x80f0
#define QCA808X_PTP_PKT_ONE_STEP_EN		BIT(11)
#define QCA808X_PTP_CF_FROM_PKT_EN		BIT(12)
#define QCA808X_PTP_EMBED_INGRESS_TS_EN		BIT(13)
#define QCA808X_PTP_TC_OFFLOAD			BIT(15)

#define QCA808X_PTP_RTC_CLK_CONFIG      	0x8017
#define QCA808X_PTP_RTC_SEL_EXTERNAL		BIT(11)

#define QCA808X_RTC_RX_SEQID_0			0x8013
#define QCA808X_RTC_RX_SEQID_1			0x8500
#define QCA808X_RTC_RX_SEQID_2			0x851a
#define QCA808X_RTC_RX_SEQID_3			0x8534
#define QCA808X_RTC_TX_SEQID_0			0x8020
#define QCA808X_RTC_TX_SEQID_1			0x8430
#define QCA808X_RTC_TX_SEQID_2			0x8441
#define QCA808X_RTC_TX_SEQID_3			0x8452

#define QCA808X_RTC_RX_PORTID_0			0x8014
#define QCA808X_RTC_RX_PORTID_1			0x8501
#define QCA808X_RTC_RX_PORTID_2			0x851b
#define QCA808X_RTC_RX_PORTID_3			0x8535
#define QCA808X_RTC_TX_PORTID_0			0x8021
#define QCA808X_RTC_TX_PORTID_1			0x8431
#define QCA808X_RTC_TX_PORTID_2			0x8442
#define QCA808X_RTC_TX_PORTID_3			0x8453

#define QCA808X_RTC_RX_TIMESTAMP_0		0x8019
#define QCA808X_RTC_RX_TIMESTAMP_1		0x8506
#define QCA808X_RTC_RX_TIMESTAMP_2		0x8520
#define QCA808X_RTC_RX_TIMESTAMP_3		0x853a
#define QCA808X_RTC_TX_TIMESTAMP_0		0x8026
#define QCA808X_RTC_TX_TIMESTAMP_1		0x8436
#define QCA808X_RTC_TX_TIMESTAMP_2		0x8447
#define QCA808X_RTC_TX_TIMESTAMP_3		0x8458
#define QCA808X_RTC_RX_FRAC_NSEC_HI		GENMASK(11, 0)
#define QCA808X_RTC_RX_MSG_TYPE			GENMASK(15, 12)
#define QCA808X_RTC_RX_FRAC_NSEC_LO		GENMASK(7, 0)

#define QCA808X_INGRESS_TRIG_NSEC_HI		0x8031
#define QCA808X_INGRESS_TRIG_NSEC_LO		0x8032

#define QCA808X_RTC_SEC_HI			0x803d
#define QCA808X_RTC_SEC_MID			0x803e
#define QCA808X_RTC_SEC_LO			0x803f
#define QCA808X_RTC_NSEC_HI			0x8040
#define QCA808X_RTC_NSEC_LO			0x8041

#define QCA808X_RTC_INC_CONF_0			0x8036
#define QCA808X_RTC_INC_NSEC			GENMASK(15, 10)
#define QCA808X_RTC_INC_FRACTION_NSEC_HI	GENMASK(9, 0)

#define QCA808X_RTC_INC_CONF_1			0x8037
#define QCA808X_RTC_INC_FRACTION_NSEC_LO	GENMASK(15, 0)

#define QCA808X_RTC_OFFSET_NSEC_HI		0x8038
#define QCA808X_RTC_OFFSET_NSEC_LO		0x8039
#define QCA808X_RTC_OFFSET_SEC_HI		0x803a
#define QCA808X_RTC_OFFSET_SEC_MID		0x803b
#define QCA808X_RTC_OFFSET_SEC_LO		0x803c
#define QCA808X_RTC_OFFSET_CONF			0x8044
#define QCA808X_RTC_OFFSET_CONF_VALID		BIT(0)

#define QCA808X_PTP_INTR_STATUS			0x80f2
#define QCA808X_INTR_PPS_IN			BIT(5)
#define QCA808X_INTR_PPS_OUT			BIT(6)

/* TX PTP timestamp ready interrupt status register (register 19 / 0x13), bit2.
 * Bit2 is set by PHY hardware when a TX PTP timestamp has been captured.
 * This bit is read-to-clear: reading the register automatically clears bit2,
 * allowing the next TX PTP packet to set it again.
 *
 * Access method differs by PHY family:
 *   QCA8081, QCA8084: MII clause 22 direct register read (phy_read)
 *   QCA8111, QCE1204: MMD 0x1f (MDIO_MMD_VEND2) clause 45 read (phy_read_mmd)
 */
#define QCA808X_INTR_STATUS			0x13
#define QCA808X_PTP_TX_TS_READY			BIT(2)

#define QCA808X_RTC_PRELOAD_SEC_HI		0x8101
#define QCA808X_RTC_PRELOAD_SEC_MID		0x8102
#define QCA808X_RTC_PRELOAD_SEC_LO		0x8103
#define QCA808X_RTC_PRELOAD_NSEC_HI		0x8104
#define QCA808X_RTC_PRELOAD_NSEC_LO		0x8105
#define QCA808X_RTC_EXT_CONF			0x8100
#define QCA808X_RTC_EXT_CONF_LOAD		BIT(0)
#define QCA808X_RTC_EXT_CONF_INC_VALID		BIT(2)

#define QCA808X_GRAND_MASTER_CTRL		0x8200
#define QCA808X_GRAND_MASTER_MODE		BIT(6)
#define QCA808X_GM_PPS_SYNC			BIT(5)
#define QCA808X_GM_PLL_MODE			BIT(4)

#define QCA808X_PPSIN_TS_SEC_HI			0x8202
#define QCA808X_PPSIN_TS_SEC_MID		0x8203
#define QCA808X_PPSIN_TS_SEC_LO			0x8204
#define QCA808X_PPSIN_TS_NSEC_HI		0x8205
#define QCA808X_PPSIN_TS_NSEC_LO		0x8206


#define QCA81XX_MMD3_PTP_OPTION			0x8550
#define QCA81XX_RX_DELAY_COMPENSATION		GENMASK(1, 0)
#define QCA81XX_TX_DELAY_COMPENSATION		GENMASK(7, 5)

#define QCA808X_PTP_BACKUP_CONFIG		0x9036
#define QCA808X_PTP_P2P_TC_EN			BIT(0)

/* Maximum time (ms) to wait for a TX PTP timestamp before dropping the SKB */
#define QCA808X_TX_TS_TIMEOUT_MS		200
/* Time budget (us) of one TX timestamp ready polling pass */
#define QCA808X_TX_TS_POLL_US			2000
/* Maximum number of TX timestamp slots (QEP11XXX: current + 3 previous) */
#define QCA808X_TX_TS_SLOT_MAX			4
/* Timestamp registers holding sec, nsec and msg_type (without frac nsec) */
#define QCA808X_TS_REGS_NO_FSEC			6
#define QCA808X_TS_REGS_ALL			7
#define QCE1204_GPIO_P0_PPS_OUT			8
#define QCE1204_GPIO_PPS_IN			7

struct qca808x_ptp_info {
	int hwts_tx_type;
	int hwts_rx_type;
	struct sk_buff_head tx_queue;
	struct sk_buff_head rx_queue;
	struct ptp_clock_info caps;
	struct ptp_clock *ptp_clock;
	struct ptp_pin_desc pin;
	struct mutex tsreg_lock;
	struct mii_timestamper mii_ts;
	struct phy_device *phydev;
	int ptp_mode;
	struct list_head list;
	bool pin_active;
	bool pps_enabled;
	bool hwts_active;
	bool perout_active;
	struct delayed_work pin_work;
	struct delayed_work pps_work;
	time64_t pps_last_sec;
};

struct qca808x_ptp_cb {
	int ptp_type;
	struct ptp_header *header;
	unsigned long enqueue_time;	/* jiffies when SKB was queued for TX timestamp */
};

struct qca808x_hwts {
	u64 clock_id;
	u16 port_number;
	u16 seq_id;
	u8 msg_type;
	u64 sec;
	u32 nsec;
	u32 fsec;
};

enum {
	PTP_TS_RX0,
	PTP_TS_RX1,
	PTP_TS_RX2,
	PTP_TS_RX3,
	PTP_TS_TX0,
	PTP_TS_TX1,	/* QEP11XXX: HW register name TX_..._PRE */
	PTP_TS_TX2,	/* QEP11XXX: HW register name TX_..._PRE2 */
	PTP_TS_TX3,	/* QEP11XXX: HW register name TX_..._PRE3 */
};

enum {
	PTP_MODE_OC_TWO_STEP,
	PTP_MODE_OC_ONE_STEP,
	PTP_MODE_E2E_TC_TWO_STEP,
	PTP_MODE_E2E_TC_ONE_STEP,
	PTP_MODE_P2P_TC_TWO_STEP,
	PTP_MODE_P2P_TC_ONE_STEP,
};

enum {
	PTP_RTC_REF_CLOCK_LOCAL,
	PTP_RTC_REF_CLOCK_SYNCE,
	PTP_RTC_REF_CLOCK_EXTERNAL,
};

static LIST_HEAD(qca8xxx_phcs);
static DEFINE_MUTEX(qca8xxx_phcs_lock);

static const char *qca_phy_driver_ptp_supported_names[] = {
	"Qualcomm QCA8081",
	"Qualcomm QCA8084",
	"Qualcomm QCA81xx",
	"Qualcomm QCE1204",
	"Qualcomm IPQ52XX internal PHY",
	"Qualcomm QEP11XXX",
};

static int __qca808x_debug_reg_read(struct phy_device *phydev, u16 reg)
{
	int ret;

	if (phydev->is_c45) {
		ret = __phy_write_mmd(phydev, MDIO_MMD_VEND2, QCA808X_DEBUG_ADDR, reg);
		if (ret < 0)
			return ret;

		return __phy_read_mmd(phydev, MDIO_MMD_VEND2, QCA808X_DEBUG_DATA);
	}

	ret = __phy_write(phydev, QCA808X_DEBUG_ADDR, reg);
	if (ret < 0)
		return ret;

	return __phy_read(phydev, QCA808X_DEBUG_DATA);
}

static int qca808x_debug_reg_mask(struct phy_device *phydev, u16 reg,
				  u16 clear, u16 set)
{
	u16 val;
	int ret;

	phy_lock_mdio_bus(phydev);
	ret = __qca808x_debug_reg_read(phydev, reg);
	if (ret < 0)
		goto debug_reg_unlock;

	val = ret & 0xffff;
	val &= ~clear;
	val |= set;

	if (phydev->is_c45)
		ret = __phy_write_mmd(phydev, MDIO_MMD_VEND2, QCA808X_DEBUG_DATA, val);
	else
		ret = __phy_write(phydev, QCA808X_DEBUG_DATA, val);

debug_reg_unlock:
	phy_unlock_mdio_bus(phydev);
	return ret;
}

static int qca808x_ptp_rtc_reference_set(struct phy_device *phydev, int ref_clock)
{
	int ret;

	ret = phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_MAIN_CONFIG,
			      QCA808X_PTP_RTC_SEL_SYNCE,
			      ref_clock == PTP_RTC_REF_CLOCK_SYNCE ? QCA808X_PTP_RTC_SEL_SYNCE : 0);
	if (ret)
		return ret;

	return phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_RTC_CLK_CONFIG,
			QCA808X_PTP_RTC_SEL_EXTERNAL,
			ref_clock == PTP_RTC_REF_CLOCK_EXTERNAL ? QCA808X_PTP_RTC_SEL_EXTERNAL : 0);
}

static int qca808x_ptp_clock_synce_clock_enable(struct phy_device *phydev,
						bool enable)
{
	if (phydev_id_compare(phydev, QCA8081_PHY_ID) || phydev_id_compare(phydev, QCA8084_PHY_ID)) {
		int ret;

		/* Enable analog synce clock output or not. */
		ret = qca808x_debug_reg_mask(phydev, QCA808X_DEBUG_ANA_CLOCK_CTRL_REG,
				QCA808X_ANALOG_PHY_SYNCE_CLOCK_EN,
				enable ? QCA808X_ANALOG_PHY_SYNCE_CLOCK_EN : 0);
		if (ret)
			return ret;
	}

	/* Enable digital synce clock output or not. */
	return phy_modify_mmd(phydev, MDIO_MMD_AN, QCA808X_MMD7_CLOCK_CTRL_REG,
			      QCA808X_DIGITAL_PHY_SYNCE_CLOCK_EN,
			      enable ? QCA808X_DIGITAL_PHY_SYNCE_CLOCK_EN : 0);

}

static int qca808x_ptp_clock_incval_mode_set(struct phy_device *phydev,
					     bool enable)
{
	return phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_MMD3_RTC_EXT_CONF,
			      QCA808X_RTC_EXT_INCVAL_SYNC_MODE,
			      enable ? QCA808X_RTC_EXT_INCVAL_SYNC_MODE : 0);
}

/* The timestamp register helpers below must be called with the MDIO bus
 * lock held, so that a full timestamp is read in one bus lock section.
 */
static int __qca808x_ptp_seqid_get(struct phy_device *phydev, int ts_type,
				   u16 *seq_id)
{
	int data;
	u32 reg;

	switch (ts_type) {
		case PTP_TS_RX0:
			reg = QCA808X_RTC_RX_SEQID_0;
			break;
		case PTP_TS_RX1:
			reg = QCA808X_RTC_RX_SEQID_1;
			break;
		case PTP_TS_RX2:
			reg = QCA808X_RTC_RX_SEQID_2;
			break;
		case PTP_TS_RX3:
			reg = QCA808X_RTC_RX_SEQID_3;
			break;
		case PTP_TS_TX0:
			reg = QCA808X_RTC_TX_SEQID_0;
			break;
		case PTP_TS_TX1:
			reg = QCA808X_RTC_TX_SEQID_1;
			break;
		case PTP_TS_TX2:
			reg = QCA808X_RTC_TX_SEQID_2;
			break;
		case PTP_TS_TX3:
			reg = QCA808X_RTC_TX_SEQID_3;
			break;
		default:
			return -EINVAL;
	}

	data = __phy_read_mmd(phydev, MDIO_MMD_PCS, reg);
	if (data < 0)
		return data;

	*seq_id = data;

	return 0;
}

static int __qca808x_ptp_portid_get(struct phy_device *phydev, int ts_type,
				    u64 *clock_id, u16 *port_num)

{
	u64 clock_id_value = 0;
	int data;
	u32 reg;

	switch (ts_type) {
	case PTP_TS_RX0:
		reg = QCA808X_RTC_RX_PORTID_0;
		break;
	case PTP_TS_RX1:
		reg = QCA808X_RTC_RX_PORTID_1;
		break;
	case PTP_TS_RX2:
		reg = QCA808X_RTC_RX_PORTID_2;
		break;
	case PTP_TS_RX3:
		reg = QCA808X_RTC_RX_PORTID_3;
		break;
	case PTP_TS_TX0:
		reg = QCA808X_RTC_TX_PORTID_0;
		break;
	case PTP_TS_TX1:
		reg = QCA808X_RTC_TX_PORTID_1;
		break;
	case PTP_TS_TX2:
		reg = QCA808X_RTC_TX_PORTID_2;
		break;
	case PTP_TS_TX3:
		reg = QCA808X_RTC_TX_PORTID_3;
		break;
	default:
		return -EINVAL;
	}

	/* clock_id is not used, just comment it out to save the time of
	 * getting HW timestamp.
	 */
#if 0
	{
		int inddex;
		for (index = 0; index < 4; index++) {
			data = __phy_read_mmd(phydev, MDIO_MMD_PCS, reg + index);
			if (data < 0)
				return data;

			clock_id_value |= data << (16 * (3 - index));
		}
	}
#endif

	data = __phy_read_mmd(phydev, MDIO_MMD_PCS, reg + 4);
	if (data < 0)
		return data;

	*port_num = data;
	*clock_id = clock_id_value;

	return 0;
}

static int __qca808x_ptp_msgtype_timestamp_get(struct phy_device *phydev, int ts_type,
					       int nregs, struct qca808x_hwts *hwts)
{
	u32 nsec_tmp = 0, fsec_tmp = 0;
	int data, index, msg_type;
	u64 sec_tmp = 0;
	u32 reg;

	switch (ts_type) {
		case PTP_TS_RX0:
			reg = QCA808X_RTC_RX_TIMESTAMP_0;
			break;
		case PTP_TS_RX1:
			reg = QCA808X_RTC_RX_TIMESTAMP_1;
			break;
		case PTP_TS_RX2:
			reg = QCA808X_RTC_RX_TIMESTAMP_2;
			break;
		case PTP_TS_RX3:
			reg = QCA808X_RTC_RX_TIMESTAMP_3;
			break;
		case PTP_TS_TX0:
			reg = QCA808X_RTC_TX_TIMESTAMP_0;
			break;
		case PTP_TS_TX1:
			reg = QCA808X_RTC_TX_TIMESTAMP_1;
			break;
		case PTP_TS_TX2:
			reg = QCA808X_RTC_TX_TIMESTAMP_2;
			break;
		case PTP_TS_TX3:
			reg = QCA808X_RTC_TX_TIMESTAMP_3;
			break;
		default:
			return -EINVAL;
	}

	for (index = 0; index < nregs; index++) {
		data = __phy_read_mmd(phydev, MDIO_MMD_PCS, reg + index);
		if (data < 0)
			return data;

		switch (index) {
		case 0:
		case 1:
		case 2:
			sec_tmp |= data << (16 * (2 - index));
			break;
		case 3:
		case 4:
			nsec_tmp |= data << (16 * (4 - index));
			break;
		case 5:
			fsec_tmp |= FIELD_GET(QCA808X_RTC_RX_FRAC_NSEC_HI, data) << 8;
			msg_type = FIELD_GET(QCA808X_RTC_RX_MSG_TYPE, data);
			break;
		case 6:
			fsec_tmp |= FIELD_GET(QCA808X_RTC_RX_FRAC_NSEC_LO, data);
			break;
		default:
			break;
		}
	}

	hwts->msg_type = msg_type;
	hwts->sec = sec_tmp;
	hwts->nsec = nsec_tmp;
	hwts->fsec = fsec_tmp;

	return 0;
}

static int qca808x_read_hwts(struct phy_device *phydev, int ts_type,
			     struct qca808x_hwts *hwts)
{
	u16 port_num = 0, seq_id;
	u64 clock_id = 0;
	int ret;

	phy_lock_mdio_bus(phydev);
	ret = __qca808x_ptp_msgtype_timestamp_get(phydev, ts_type,
						  QCA808X_TS_REGS_ALL, hwts);
	if (!ret)
		ret = __qca808x_ptp_seqid_get(phydev, ts_type, &seq_id);
	if (!ret)
		ret = __qca808x_ptp_portid_get(phydev, ts_type, &clock_id,
					       &port_num);
	phy_unlock_mdio_bus(phydev);
	if (ret)
		return ret;

	hwts->clock_id = clock_id;
	hwts->port_number = port_num;
	hwts->seq_id = seq_id;

	return 0;
}

static bool qca808x_match_hwts(struct ptp_header *header, int type,
			       struct qca808x_hwts *hwts)
{
	return be16_to_cpu(header->sequence_id) == hwts->seq_id &&
	       ptp_get_msgtype(header, type) == hwts->msg_type &&
	       be16_to_cpu(header->source_port_identity.port_number) == hwts->port_number;
}

/* Read one TX timestamp slot with the minimum number of MDIO accesses.
 *
 * The TX timestamp slots always record the local port, so the port identity
 * is not read, and the unused fractional nanosecond register is skipped. This
 * keeps the time between the packet egress and the TX timestamp delivery to
 * the socket as short as possible.
 */
static int __qca808x_read_tx_hwts(struct phy_device *phydev, int ts_type,
				  struct qca808x_hwts *hwts)
{
	int ret;

	ret = __qca808x_ptp_msgtype_timestamp_get(phydev, ts_type,
						  QCA808X_TS_REGS_NO_FSEC, hwts);
	if (ret)
		return ret;

	return __qca808x_ptp_seqid_get(phydev, ts_type, &hwts->seq_id);
}

static bool qca808x_match_tx_hwts(struct ptp_header *header, int type,
				  struct qca808x_hwts *hwts)
{
	return be16_to_cpu(header->sequence_id) == hwts->seq_id &&
	       ptp_get_msgtype(header, type) == hwts->msg_type;
}

/* Number of TX timestamp slots of the PHY.
 *
 * QEP11XXX latches up to 4 TX timestamps, the current capture (TX0) plus the
 * 3 previous captures (TX1-TX3, HW register name *_PRE, *_PRE2, *_PRE3), so
 * the timestamps of back-to-back PTP event messages are not overwritten
 * before they are read. The other PHYs only have the TX0 slot.
 */
static int qca808x_tx_ts_slot_count(struct phy_device *phydev)
{
	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QEP11XXX_PHY_ID, 0x00ffffff))
		return QCA808X_TX_TS_SLOT_MAX;

	return 1;
}

/* Return the index of the first slot in hwts[0..nslots) that is not set in
 * the used bitmap and matches the TX PTP skb, or -1 if there is none.
 */
static int qca808x_find_tx_hwts(struct sk_buff *skb, struct qca808x_hwts *hwts,
				int nslots, unsigned long used)
{
	struct qca808x_ptp_cb *ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
	int i;

	for (i = 0; i < nslots; i++) {
		if (test_bit(i, &used))
			continue;

		if (qca808x_match_tx_hwts(ptp_cb->header, ptp_cb->ptp_type, &hwts[i]))
			return i;
	}

	return -1;
}

/**
 * __qca808x_ptp_tx_ts_ready - Read TX PTP timestamp ready interrupt status.
 *
 * Reads register 0x13 bit2 which is set by the PHY hardware when a TX PTP
 * timestamp has been captured. This bit is read-to-clear, so reading it also
 * clears it, allowing the next TX PTP packet to set it again.
 *
 * The register access method differs by PHY family:
 *   QCA8081, QCA8084: MII clause 22 direct register (phy_read)
 *   QCA8111, QCE1204, QEP11XXX: MMD 0x1f (MDIO_MMD_VEND2) clause 45 (phy_read_mmd)
 *
 * The caller must hold the MDIO bus lock.
 *
 * Returns 1 if timestamp is ready, 0 if not ready or on error.
 */
static int __qca808x_ptp_tx_ts_ready(struct phy_device *phydev)
{
	int status;

	if (phydev_id_compare(phydev, QCA8081_PHY_ID) ||
	    phydev_id_compare(phydev, QCA8084_PHY_ID)) {
		/* QCA8081/QCA8084: MII clause 22 direct register access */
		status = __phy_read(phydev, QCA808X_INTR_STATUS);
	} else {
		/* QCA8111/QCE1204/QEP11XXX: MMD 0x1f (MDIO_MMD_VEND2) clause 45 access */
		status = __phy_read_mmd(phydev, MDIO_MMD_VEND2, QCA808X_INTR_STATUS);
	}

	if (status < 0)
		return 0;

	return (status & QCA808X_PTP_TX_TS_READY) ? 1 : 0;
}

static int qca808x_ptp_tx_ts_ready(struct phy_device *phydev)
{
	int ret;

	phy_lock_mdio_bus(phydev);
	ret = __qca808x_ptp_tx_ts_ready(phydev);
	phy_unlock_mdio_bus(phydev);

	return ret;
}

/**
 * tx_timestamp_work - Process pending TX PTP timestamp SKBs.
 *
 * The PHY's TX timestamp interrupt bit (QCA808X_INTR_STATUS bit2) is
 * read-to-clear, so it is never re-read once it has been seen set.
 *
 * ptp4l only waits tx_timestamp_timeout (10 ms by default) for the TX
 * timestamp, so this path is latency critical:
 *  1. Expire timed-out SKBs from the front of the queue.
 *  2. Poll the interrupt bit for up to QCA808X_TX_TS_POLL_US. The budget is
 *     time based since the cost of one MDIO read depends on the bus (sleeping
 *     MDIO controller vs AHB access). The ready bit and, once it is set, the
 *     timestamp registers are read in one MDIO bus lock section. The bus is
 *     shared with other PHYs that are polled by phylib and SSDK, taking the
 *     lock once per poll avoids waiting behind those accesses for each of
 *     the timestamp registers.
 *  3. If not ready, return true so that do_aux_work re-runs immediately.
 *     Waiting for the next jiffy (10 ms at HZ=100) alone exceeds the ptp4l
 *     timeout.
 *  4. If ready, match the queued SKBs against the TX timestamp slots read
 *     (see qca808x_tx_ts_slot_count()). Every SKB that matches a slot gets
 *     its timestamp. The SKBs are transmitted in queue order, so the SKBs
 *     queued before the last matched one that match no slot are stale (their
 *     timestamps were overwritten by newer packets) and are dropped. The SKBs
 *     after the last matched one may not be transmitted yet, so they are kept
 *     for the next timestamp or for the timeout of step 1.
 *  5. Return true if more SKBs remain, so the next timestamp is collected.
 */
static bool tx_timestamp_work(struct qca808x_ptp_info *ptp_info)
{
	struct qca808x_hwts hwts[QCA808X_TX_TS_SLOT_MAX] = {};
	struct sk_buff *matched_skb[QCA808X_TX_TS_SLOT_MAX];
	int matched_slot[QCA808X_TX_TS_SLOT_MAX];
	struct phy_device *phydev = ptp_info->phydev;
	struct skb_shared_hwtstamps shhwtstamps;
	struct sk_buff *skb, *tmp, *last = NULL;
	struct qca808x_ptp_cb *ptp_cb;
	struct sk_buff_head stale;
	int i, nslots, nread = 0;
	int nmatched = 0;
	unsigned long used = 0;
	unsigned long flags;
	struct timespec64 ts;
	bool ts_ready = false;
	ktime_t deadline;

	memset(&shhwtstamps, 0, sizeof(shhwtstamps));

	/* Step 1: Expire timed-out SKBs from the front of the queue. */
	while ((skb = skb_peek(&ptp_info->tx_queue))) {
		ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
		if (!time_after(jiffies, ptp_cb->enqueue_time +
				msecs_to_jiffies(QCA808X_TX_TS_TIMEOUT_MS)))
			break;
		skb_dequeue(&ptp_info->tx_queue);
		phydev_warn(ptp_info->phydev,
			    "TX timestamp timeout: seq_id=%d msg_type=%d\n",
			    be16_to_cpu(ptp_cb->header->sequence_id),
			    ptp_get_msgtype(ptp_cb->header, ptp_cb->ptp_type));
		kfree_skb(skb);
	}

	if (skb_queue_empty(&ptp_info->tx_queue))
		return false;

	/* Only read as many slots as SKBs are waiting, so that the common case
	 * of one pending SKB costs the TX0 slot read only.
	 */
	nslots = min_t(int, qca808x_tx_ts_slot_count(phydev),
		       skb_queue_len(&ptp_info->tx_queue));

	/* Step 2: Poll for the TX timestamp interrupt bit (read-to-clear).
	 * Break as soon as the bit is set; do NOT re-read the register after
	 * it has been cleared.
	 *
	 * Step 3: Once the bit is set, read the timestamp slots in the same
	 * bus lock section. Stop at the first slot that fails to be read.
	 *
	 * For AHB-based PHYs (IPQ52XX_PHY), the register access is fast, so
	 * insert a 10 us delay per iteration to avoid hammering the register.
	 */
	deadline = ktime_add_us(ktime_get(), QCA808X_TX_TS_POLL_US);
	do {
		phy_lock_mdio_bus(phydev);
		ts_ready = __qca808x_ptp_tx_ts_ready(phydev);
		if (ts_ready) {
			for (nread = 0; nread < nslots; nread++) {
				if (__qca808x_read_tx_hwts(phydev, PTP_TS_TX0 + nread,
							   &hwts[nread]))
					break;
			}
		}
		phy_unlock_mdio_bus(phydev);

		if (ts_ready)
			break;

		if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
				   IPQ52XX_PHY_ID, 0x00ffffff))
			udelay(10);
	} while (ktime_before(ktime_get(), deadline));

	if (!ts_ready)
		return true;	/* Not ready yet, re-run the work immediately */

	if (!nread)
		return !skb_queue_empty(&ptp_info->tx_queue);

	/* Step 4: Find the last queued SKB that matches a slot, then unlink
	 * the SKBs up to it: the matched ones get their timestamps, the
	 * others are stale. A slot is consumed by one SKB only.
	 */
	__skb_queue_head_init(&stale);
	spin_lock_irqsave(&ptp_info->tx_queue.lock, flags);
	skb_queue_walk(&ptp_info->tx_queue, skb) {
		if (qca808x_find_tx_hwts(skb, hwts, nread, 0) >= 0)
			last = skb;
	}

	if (last) {
		skb_queue_walk_safe(&ptp_info->tx_queue, skb, tmp) {
			i = qca808x_find_tx_hwts(skb, hwts, nread, used);
			__skb_unlink(skb, &ptp_info->tx_queue);
			if (i >= 0) {
				set_bit(i, &used);
				matched_skb[nmatched] = skb;
				matched_slot[nmatched] = i;
				nmatched++;
			} else {
				__skb_queue_tail(&stale, skb);
			}

			if (skb == last)
				break;
		}
	}
	spin_unlock_irqrestore(&ptp_info->tx_queue.lock, flags);

	/* Deliver the timestamps in the TX order. */
	for (i = 0; i < nmatched; i++) {
		ts.tv_sec  = hwts[matched_slot[i]].sec;
		ts.tv_nsec = hwts[matched_slot[i]].nsec;
		shhwtstamps.hwtstamp = ns_to_ktime(timespec64_to_ns(&ts));
		skb_complete_tx_timestamp(matched_skb[i], &shhwtstamps);
	}

	/* Stale: the timestamp of the SKB was overwritten by a newer packet. */
	while ((skb = __skb_dequeue(&stale))) {
		ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
		phydev_warn(phydev,
			    "TX timestamp stale: seq_id=%d msg_type=%d\n",
			    be16_to_cpu(ptp_cb->header->sequence_id),
			    ptp_get_msgtype(ptp_cb->header, ptp_cb->ptp_type));
		kfree_skb(skb);
	}

	/* Step 5: Reschedule if more SKBs are waiting for their timestamps. */
	return !skb_queue_empty(&ptp_info->tx_queue);
}

static bool qca808x_need_ingress_ts_trigger(struct phy_device *phydev, int msg_type)
{
	struct qca808x_ptp_info *ptp_info = container_of(phydev->mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);
	bool triggered = false;

	if (ptp_info->ptp_mode == PTP_MODE_E2E_TC_ONE_STEP ||
	    (ptp_info->ptp_mode == PTP_MODE_P2P_TC_ONE_STEP &&
	     msg_type == PTP_MSGTYPE_SYNC))
		triggered = true;

	return triggered;
}

static int qca808x_ingress_trigger_timestamp_config(struct phy_device *ingress_phydev,
						    int msg_type,
						    struct timespec64 ts)
{
	struct qca808x_ptp_info *ptp_info;
	struct phy_device *phydev;
	struct list_head *this;

	if (!qca808x_need_ingress_ts_trigger(ingress_phydev, msg_type))
		return 0;

	mutex_lock(&qca8xxx_phcs_lock);
	list_for_each(this, &qca8xxx_phcs) {
		ptp_info = list_entry(this, struct qca808x_ptp_info, list);
		phydev = ptp_info->phydev;

		if (phydev == ingress_phydev)
			continue;

		if (qca808x_need_ingress_ts_trigger(phydev, msg_type)) {
			phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_INGRESS_TRIG_NSEC_HI,
				      upper_16_bits(ts.tv_nsec));
			phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_INGRESS_TRIG_NSEC_LO,
				      lower_16_bits(ts.tv_nsec));
		}
	}
	mutex_unlock(&qca8xxx_phcs_lock);

	return 0;
}

static void rx_timestamp_work(struct qca808x_ptp_info *ptp_info)
{
	struct skb_shared_hwtstamps *shhwtstamps = NULL;
	struct qca808x_hwts hwts = {};
	struct qca808x_ptp_cb *ptp_cb;
	int ret, ts_type, msg_type;
	struct timespec64 ts;
	struct sk_buff *skb;
	bool ts_match;

	/* Deliver packets */
	while ((skb = skb_dequeue(&ptp_info->rx_queue))) {
		ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
		msg_type = ptp_get_msgtype(ptp_cb->header, ptp_cb->ptp_type);

		ts_match = false;
		for (ts_type = PTP_TS_RX0; ts_type <= PTP_TS_RX3; ts_type++) {
			ret = qca808x_read_hwts(ptp_info->phydev, ts_type, &hwts);
			if (ret)
				continue;

			ts_match = qca808x_match_hwts(ptp_cb->header, ptp_cb->ptp_type, &hwts);
			if (ts_match)
				break;
		}

		if (ts_match) {
			ts.tv_sec = hwts.sec;
			ts.tv_nsec = hwts.nsec;

			phydev_dbg(ptp_info->phydev,
				   "[PHC] rxtstamp(register): [seq: %u msg_type: %u ptp_class: 0x%x ts: %llu.%09u]\n",
				   hwts.seq_id, hwts.msg_type, ptp_cb->ptp_type,
				   (unsigned long long)ts.tv_sec, (u32)ts.tv_nsec);

			qca808x_ingress_trigger_timestamp_config(ptp_info->phydev,
								 msg_type, ts);
			shhwtstamps = skb_hwtstamps(skb);
			shhwtstamps->hwtstamp = ns_to_ktime(timespec64_to_ns(&ts));
			netif_rx(skb);
		} else {
			phydev_warn(ptp_info->phydev,
				    "RX timestamp does not match the skb sequence_id %d, msg_type %d\n",
				    be16_to_cpu(ptp_cb->header->sequence_id),
				    msg_type);
		}
	}
}

static int qca808x_ptp_settime(struct ptp_clock_info *ptp,
			       const struct timespec64 *ts)
{
	struct qca808x_ptp_info *clock = container_of(ptp,
						      struct qca808x_ptp_info,
						      caps);
	struct phy_device *phydev = clock->phydev;

	phydev_dbg(phydev, "[PHC] settime: sec=%lld nsec=%ld\n",
		   (long long)ts->tv_sec, ts->tv_nsec);

	mutex_lock(&clock->tsreg_lock);
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_PRELOAD_SEC_HI, upper_32_bits(ts->tv_sec) & 0xffff);
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_PRELOAD_SEC_MID, upper_16_bits(ts->tv_sec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_PRELOAD_SEC_LO, lower_16_bits(ts->tv_sec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_PRELOAD_NSEC_HI, upper_16_bits(ts->tv_nsec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_PRELOAD_NSEC_LO, lower_16_bits(ts->tv_nsec));
	phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_EXT_CONF, 0, QCA808X_RTC_EXT_CONF_LOAD);
	mutex_unlock(&clock->tsreg_lock);

	return 0;
}

/**
 * qca808x_ptp_gettimex() - Read the PHC time with system timestamps
 * @ptp: PTP clock info
 * @ts: returned PHC time
 * @sts: returned system timestamps around the PHC sample, may be NULL
 *
 * The RTC is read by 5 MDIO reads, starting with the high seconds
 * register, which is taken as the point where the RTC is sampled. The
 * system time is only taken around that first read, so that the bus lock
 * wait and the remaining reads are not counted into the PHC to system
 * time offset measurement, e.g. by phc2sys. All reads are done in one
 * MDIO bus lock section, so that other bus users can't delay the reads
 * after the sample.
 *
 * Return: 0 on success, negative error code on MDIO read failure.
 */
static int qca808x_ptp_gettimex(struct ptp_clock_info *ptp,
				struct timespec64 *ts,
				struct ptp_system_timestamp *sts)
{
	static const u16 regs[] = {
		QCA808X_RTC_SEC_HI, QCA808X_RTC_SEC_MID, QCA808X_RTC_SEC_LO,
		QCA808X_RTC_NSEC_HI, QCA808X_RTC_NSEC_LO,
	};
	struct qca808x_ptp_info *clock = container_of(ptp,
						      struct qca808x_ptp_info,
						      caps);
	struct phy_device *phydev = clock->phydev;
	u32 val[ARRAY_SIZE(regs)];
	time64_t sec;
	s64 nsec;
	int i, ret = 0;

	mutex_lock(&clock->tsreg_lock);
	phy_lock_mdio_bus(phydev);
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		if (i == 0)
			ptp_read_system_prets(sts);
		ret = __phy_read_mmd(phydev, MDIO_MMD_PCS, regs[i]);
		if (i == 0)
			ptp_read_system_postts(sts);
		if (ret < 0)
			break;
		val[i] = ret;
	}
	phy_unlock_mdio_bus(phydev);
	mutex_unlock(&clock->tsreg_lock);

	if (ret < 0)
		return ret;

	sec = ((time64_t)val[0] << 32) | (val[1] << 16) | val[2];
	nsec = (val[3] << 16) | val[4];
	set_normalized_timespec64(ts, sec, nsec);

	phydev_dbg(phydev, "[PHC] gettime: sec=%lld nsec=%ld\n",
		   (long long)ts->tv_sec, ts->tv_nsec);

	return 0;
}

static int qca808x_ptp_adjtime(struct ptp_clock_info *ptp, s64 delta)
{
	struct qca808x_ptp_info *clock = container_of(ptp,
						      struct qca808x_ptp_info,
						      caps);
	struct phy_device *phydev = clock->phydev;
	struct timespec64 ts;

	phydev_dbg(phydev, "[PHC] adjtime: delta=%lld ns\n", (long long)delta);

	ts = ns_to_timespec64(delta);

	mutex_lock(&clock->tsreg_lock);
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_SEC_HI, upper_32_bits(ts.tv_sec) & 0xffff);
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_SEC_MID, upper_16_bits(ts.tv_sec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_SEC_LO, lower_16_bits(ts.tv_sec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_NSEC_HI, upper_16_bits(ts.tv_nsec));
	phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_NSEC_LO, lower_16_bits(ts.tv_nsec));
	phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_OFFSET_CONF, 0, QCA808X_RTC_OFFSET_CONF_VALID);
	mutex_unlock(&clock->tsreg_lock);

	return 0;
}

static int qca808x_ptp_rtc_incval_set(struct phy_device *phydev, u32 nsec, u32 fsec)
{
	u16 data;
	int ret;

	data = FIELD_PREP(QCA808X_RTC_INC_NSEC, nsec);
	data |= FIELD_PREP(QCA808X_RTC_INC_FRACTION_NSEC_HI, (fsec >> 16) & 0x3ff);

	ret = phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_INC_CONF_0, data);
	if (ret)
		return ret;

	data = FIELD_PREP(QCA808X_RTC_INC_FRACTION_NSEC_LO, fsec & 0xffff);

	ret = phy_write_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_INC_CONF_1, data);
	if (ret)
		return ret;

	return phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_RTC_EXT_CONF,
			      0, QCA808X_RTC_EXT_CONF_INC_VALID);
}

/* adj = scaled_ppm * (8 or 5) * 2^26 / (10^6 * 2^16)
 * which simplifies to:
 * adj = scaled_ppm * 2^7 / 5^6
 */
static int qca808x_ptp_adjfine(struct ptp_clock_info *ptp, long scaled_ppm)
{
	struct qca808x_ptp_info *clock = container_of(ptp,
						      struct qca808x_ptp_info,
						      caps);
	struct phy_device *phydev = clock->phydev;
	u32 nsec = QCA808X_PTP_TICK_RATE_125M;
	bool neg_adj = false;
	u64 adj, diff;
	int ret;

	if (phydev->speed >= SPEED_2500)
		nsec = QCA808X_PTP_TICK_RATE_200M;

	if (scaled_ppm < 0) {
		neg_adj = true;
		scaled_ppm = -scaled_ppm;
	}

	adj = scaled_ppm << 4;
	diff = div_u64(adj * nsec, 15625);
	adj = (nsec << 26) + (neg_adj ? -diff : diff);

	phydev_dbg(phydev, "[PHC] adjfine: scaled_ppm=%ld neg=%d nsec_per_tick=%u adj=0x%llx\n",
		   scaled_ppm, neg_adj, nsec, (unsigned long long)adj);

	mutex_lock(&clock->tsreg_lock);
	ret = qca808x_ptp_rtc_incval_set(phydev, adj >> 26, adj & GENMASK(25, 0));
	mutex_unlock(&clock->tsreg_lock);

	return ret;
}

static int qca808x_ppsin_gettime(struct phy_device *phydev,
				 struct timespec64 *ts)
{
	time64_t sec;
	s64 nsec;

	sec = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PPSIN_TS_SEC_HI);
	sec <<= 16;
	sec |= phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PPSIN_TS_SEC_MID);
	sec <<= 16;
	sec |= phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PPSIN_TS_SEC_LO);

	nsec = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PPSIN_TS_NSEC_HI);
	nsec <<= 16;
	nsec |= phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PPSIN_TS_NSEC_LO);

	set_normalized_timespec64(ts, sec, nsec);

	return 0;
}

/* Report the latched PPS_IN timestamp, called with tsreg_lock held once
 * INT_PPS_IN has been read set.
 */
static void qca808x_ptp_extts_report(struct qca808x_ptp_info *clock)
{
	struct ptp_clock_event event;
	struct timespec64 ts;

	qca808x_ppsin_gettime(clock->phydev, &ts);
	event.type = PTP_CLOCK_EXTTS;
	event.timestamp = timespec64_to_ns(&ts);
	event.index = 0;
	ptp_clock_event(clock->ptp_clock, &event);
}

static void qca808x_ptp_extts_work(struct work_struct *pin_work)
{
	struct qca808x_ptp_info *clock = container_of(pin_work,
					 struct qca808x_ptp_info, pin_work.work);
	struct phy_device *phydev = clock->phydev;
	u16 reg;

	mutex_lock(&clock->tsreg_lock);
	if (!clock->pin_active) {
		mutex_unlock(&clock->tsreg_lock);
		return;
	}

	reg = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_INTR_STATUS);
	if (reg & QCA808X_INTR_PPS_IN)
		qca808x_ptp_extts_report(clock);

	schedule_delayed_work(&clock->pin_work, QCA808X_PIN_WORK_TIMEOUT);
	mutex_unlock(&clock->tsreg_lock);
}

/* Re-arm the PPS work after delay, unless PPS has been disabled meanwhile */
static void qca808x_ptp_pps_rearm(struct qca808x_ptp_info *clock,
				  unsigned long delay)
{
	mutex_lock(&clock->tsreg_lock);
	if (clock->pps_enabled)
		schedule_delayed_work(&clock->pps_work, delay);
	mutex_unlock(&clock->tsreg_lock);
}

/**
 * qca808x_ptp_pps_work() - Deliver PTP_CLK_REQ_PPS events to the PPS subsystem
 * @work: pps_work of the PHC
 *
 * A PPS event carries the system time at which the PHC crossed its second
 * boundary S.000000000, e.g. phc2sys -d steers the system clock by it. The
 * PHC has no interrupt for its second boundary, so it is sampled with system
 * timestamps by qca808x_ptp_gettimex() just after the boundary, and the
 * system time of the boundary is derived from the sample:
 *
 *   ts_real = sys - n, for the PHC sample S.n and the system time sys of it
 *
 * The error is the system to PHC rate difference over n, i.e. negligible.
 *
 * phc2sys drops a PPS event when it reads the PHC more than 10 ms after the
 * boundary, which is the jiffy granularity with HZ=100. So the delayed work
 * only wakes QCA808X_PPS_EARLY_NS before the boundary, and a fine sleep gets
 * to QCA808X_PPS_LATE_NS after it.
 *
 * The PPS_IN pin and QCA808X_PTP_INTR_STATUS are not used, so PPS events run
 * independently of EXTTS and PEROUT.
 */
static void qca808x_ptp_pps_work(struct work_struct *work)
{
	struct qca808x_ptp_info *clock = container_of(work,
					 struct qca808x_ptp_info, pps_work.work);
	struct ptp_system_timestamp sts;
	struct ptp_clock_event event;
	struct timespec64 ts;
	s64 wait, sys;
	bool enabled;

	mutex_lock(&clock->tsreg_lock);
	enabled = clock->pps_enabled;
	mutex_unlock(&clock->tsreg_lock);
	if (!enabled)
		return;

	if (qca808x_ptp_gettimex(&clock->caps, &ts, NULL))
		goto err;

	wait = NSEC_PER_SEC - ts.tv_nsec + QCA808X_PPS_LATE_NS;
	if (wait > QCA808X_PPS_EARLY_NS) {
		qca808x_ptp_pps_rearm(clock,
				      nsecs_to_jiffies(wait - QCA808X_PPS_EARLY_NS));
		return;
	}

	usleep_range(div_s64(wait, NSEC_PER_USEC),
		     div_s64(wait, NSEC_PER_USEC) + 100);

	if (qca808x_ptp_gettimex(&clock->caps, &ts, &sts))
		goto err;

	if (ts.tv_sec != clock->pps_last_sec &&
	    ts.tv_nsec < QCA808X_PPS_MAX_NS) {
		sys = (timespec64_to_ns(&sts.pre_ts) +
		       timespec64_to_ns(&sts.post_ts)) >> 1;
		memset(&event, 0, sizeof(event));
		event.type = PTP_CLOCK_PPSUSR;
		event.pps_times.ts_real = ns_to_timespec64(sys - ts.tv_nsec);
		ptp_clock_event(clock->ptp_clock, &event);
		clock->pps_last_sec = ts.tv_sec;
	}

	wait = NSEC_PER_SEC - ts.tv_nsec - QCA808X_PPS_EARLY_NS;
	qca808x_ptp_pps_rearm(clock, nsecs_to_jiffies(max_t(s64, wait, 0)));
	return;

err:
	qca808x_ptp_pps_rearm(clock, QCA808X_PIN_WORK_TIMEOUT);
}

/* QCA8111 and QEP11XXX use the same PHY TLMM PPS pins, accessed by
 * qca81xx_soc_modify(): GPIO5 is PPS_IN and GPIO10 is PPS_OUT.
 */
static bool qca81xx_ptp_pps_gpio_family(struct phy_device *phydev)
{
	return phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      QCA8111_PHY_ID, 0x00ffffff) ||
	       phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      QEP11XXX_PHY_ID, 0x00ffffff);
}

/* PPS_OUT of several PHYs may be wired together, so a PPS_OUT pin is only
 * muxed to its PPS function while PEROUT is enabled on that port. Otherwise
 * it is a normal GPIO with output disabled, so it never drives the shared line.
 */
static int qca81xx_ptp_ppsout_pin_config(struct phy_device *phydev, bool en)
{
	int pin_id;

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QCE1204_PHY_ID, 0x00ffffff)) {
		/*
		 * QCE1204 PHY0-3: TLMM GPIO8-11 = P0-P3_PPS_OUT (primary function = BIT(2)).
		 * PHY MDIO address low 2 bits (0-3) select GPIO8-11 respectively.
		 */
		pin_id = QCE1204_GPIO_P0_PPS_OUT + (phydev->mdio.addr & 0x3);

		/* GPIO8/9 may be in LED mode from qce1204_phy_tlmm_init() */
		if (en)
			return qce1204_soc_modify(phydev, QCE1204_TO_TLMM_CFG_REG(pin_id),
						  QCE1204_TLMM_FUNC_MASK | QCE1204_TLMM_LED_MODE,
						  BIT(2));

		return qce1204_soc_modify(phydev, QCE1204_TO_TLMM_CFG_REG(pin_id),
					  QCE1204_TLMM_FUNC_MASK | QCE1204_TLMM_GPIO_OE |
					  QCE1204_TLMM_LED_MODE, 0);
	} else if (qca81xx_ptp_pps_gpio_family(phydev)) {
		/* QCA8111/QEP11XXX: TLMM GPIO10 = PPS_OUT (alt function = BIT(2)) */
		pin_id = GPIO10_PPS_OUT;

		if (en)
			return qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
						  TLMM_FUNC_MASK, BIT(2));

		return qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
					  TLMM_FUNC_MASK | TLMM_GPIO_OE, 0);
	}

	return 0;
}

static int qca81xx_ptp_ppsin_pin_config(struct phy_device *phydev, bool en)
{
	int pin_id;

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QCE1204_PHY_ID, 0x00ffffff)) {
		/*
		 * QCE1204: GPIO7 (PPS_IN) is a single shared pin for all 4 ports
		 * of one chip.  Use the per-chip ppsin_refcount in qce1204_shared_priv
		 * so that each QCE1204 chip in the system maintains an independent
		 * reference count.  The shared_priv is allocated once per chip package
		 * via devm_of_phy_package_join() and zero-initialised, so the counter
		 * starts at 0 without explicit initialisation.
		 */
		struct qce1204_shared_priv *shared_priv;
		int ret;

		if (!phydev->shared || !phydev->shared->priv)
			return -EINVAL;

		shared_priv = (struct qce1204_shared_priv *)phydev->shared->priv;
		pin_id = QCE1204_GPIO_PPS_IN;

		if (en) {
			if (atomic_inc_return(&shared_priv->ppsin_refcount) != 1)
				return 0;  /* already configured by another port on this chip */
		} else {
			/* Use atomic_dec_if_positive() to prevent the refcount from going
			 * negative.  Tools like ts2phc issue a disable ioctl before enable
			 * as a cleanup step; with a plain atomic_dec_return() that would
			 * drive the counter to -1 so the subsequent enable increments it
			 * back to 0 (not 1) and the GPIO configuration is never applied.
			 * atomic_dec_if_positive() only decrements when the value is > 0,
			 * returning the new value on success or -1 if already 0.
			 */
			if (atomic_dec_if_positive(&shared_priv->ppsin_refcount) != 0)
				return 0;  /* was 0 (nothing to disable) or still > 0 (in use) */
		}

		/* GPIO7 may be in LED mode from qce1204_phy_tlmm_init() */
		if (en)
			ret = qce1204_soc_modify(phydev, QCE1204_TO_TLMM_CFG_REG(pin_id),
						 QCE1204_TLMM_FUNC_MASK | QCE1204_TLMM_LED_MODE,
						 BIT(2));
		else
			ret = qce1204_soc_modify(phydev, QCE1204_TO_TLMM_CFG_REG(pin_id),
						 QCE1204_TLMM_FUNC_MASK | QCE1204_TLMM_GPIO_OE |
						 QCE1204_TLMM_LED_MODE, 0);
		if (ret) {
			/* Roll back the refcount adjustment above so a retry sees the
			 * pin's true un-configured/still-configured state instead of
			 * a permanently desynced counter.
			 */
			if (en)
				atomic_dec(&shared_priv->ppsin_refcount);
			else
				atomic_inc(&shared_priv->ppsin_refcount);
		}

		return ret;
	} else if (qca81xx_ptp_pps_gpio_family(phydev)) {
		pin_id = GPIO5_PPS_IN;

		if (en)
			return qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
						  TLMM_FUNC_MASK, BIT(2));

		return qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
					  TLMM_FUNC_MASK | TLMM_GPIO_OE, 0);
	}

	return 0;
}

/* GPIO5_PPS_IN and GPIO10_PPS_OUT are left out on purpose: they may be wired
 * to other PHYs and are only muxed on request by qca81xx_ptp_ppsin_pin_config()
 * and qca81xx_ptp_ppsout_pin_config().
 */
static int qca81xx_ptp_synce_pin_config(struct phy_device *phydev, bool en)
{
	int ret, pin_id;

	for (pin_id = GPIO6_TOD_IN; pin_id <= GPIO7_REFCLK_IN; pin_id++) {
		ret = qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
					 TLMM_FUNC_MASK, en ? BIT(2) : 0);
		if (ret)
			return ret;
	}

	for (pin_id = GPIO11_TOD_OUT; pin_id <= GPIO12_CLK125_TDI; pin_id++) {
		ret = qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(pin_id),
					 TLMM_FUNC_MASK, en ? BIT(2) : 0);
		if (ret)
			return ret;
	}

	return 0;
}

/* Start PPS_IN/PPS_OUT as normal GPIO, PTP_CLK_REQ_* enables them on request. */
static int qca81xx_ptp_pps_pin_init(struct phy_device *phydev)
{
	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QCE1204_PHY_ID, 0x00ffffff)) {
		int ret;

		/*
		 * GPIO7 (PPS_IN) is shared by all ports, GPIO8-11 are P0-P3_PPS_OUT.
		 * Override the LED mux from qce1204_phy_tlmm_init(), PTP_CLK_REQ_*
		 * enables the PPS function on request.
		 */
		ret = qce1204_soc_modify(phydev, QCE1204_TO_TLMM_CFG_REG(QCE1204_GPIO_PPS_IN),
					 QCE1204_TLMM_FUNC_MASK | QCE1204_TLMM_GPIO_OE |
					 QCE1204_TLMM_LED_MODE, 0);
		if (ret)
			return ret;

		return qca81xx_ptp_ppsout_pin_config(phydev, false);
	} else if (qca81xx_ptp_pps_gpio_family(phydev)) {
		int ret;

		ret = qca81xx_soc_modify(phydev, TO_TLMM_CFG_REG(GPIO5_PPS_IN),
					 TLMM_FUNC_MASK | TLMM_GPIO_OE, 0);
		if (ret)
			return ret;

		return qca81xx_ptp_ppsout_pin_config(phydev, false);
	}

	return 0;
}

/* QCA8111, QCE1204, QEP11XXX and IPQ52XX ("internal_phc") gate their RTC
 * input clock behind qca81xx_ptp_clock_set(); QCA8081/QCA8084 don't need it.
 */
static bool qca81xx_ptp_clock_gated_family(struct phy_device *phydev)
{
	return phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      QCA8111_PHY_ID, 0x00ffffff) ||
	       phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      IPQ52XX_PHY_ID, 0x00ffffff) ||
	       phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      QCE1204_PHY_ID, 0x00ffffff) ||
	       phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			      QEP11XXX_PHY_ID, 0x00ffffff);
}

static int qca81xx_ptp_clock_set(struct phy_device *phydev, bool enable)
{
	int ret;

	ret = phy_modify_mmd(phydev, MDIO_MMD_PMAPMD, QCA81XX_MMD1_SYNCE_CLK_CTRL,
			     QCA81XX_SYNCE_CLK_DISABLE,
			     enable ? 0 : QCA81XX_SYNCE_CLK_DISABLE);
	if (ret)
		return ret;

	ret = qca81xx_phy_debug_modify(phydev, QCA81XX_DBG_PORT31,
				       QCA81XX_1588_EN,
				       enable ? QCA81XX_1588_EN : 0);
	if (ret)
		return ret;

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD], QCA8111_PHY_ID, 0x00ffffff))
		ret = qca81xx_ptp_synce_pin_config(phydev, enable);

	return ret;
}

static int qca808x_ptp_enable_set(struct phy_device *phydev, bool en, bool one_step)
{
	int data = 0, mask;

	mask = QCA808X_PTP_BYPASS;
	mask |= QCA808X_DISABLE_1588_PHY;
	mask |= QCA808X_PTP_CLK_MODE_ONE_STEP;

	if (!en)
		data = QCA808X_PTP_BYPASS | QCA808X_DISABLE_1588_PHY;

	if (one_step)
		data |= QCA808X_PTP_CLK_MODE_ONE_STEP;

	return phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_MAIN_CONFIG,
			      mask, data);
}

/* qca808x_hwtstamp() (SIOCSHWTSTAMP) and qca808x_ptp_enable() (EXTTS/PEROUT/PPS
 * on the PHC char device, as driven directly by ts2phc/phc2sys) are independent
 * triggers that share the same PTP-block-bypass and, on qca81xx_ptp_clock_gated_family()
 * chips, RTC-input-clock gate. Route every write through this helper with
 * qca808x_ptp_clock_domain_wanted() so that one trigger turning off never gates
 * a clock another trigger still needs, and so the one-step mode bit (also in
 * QCA808X_PTP_MAIN_CONFIG's mask) is re-asserted from clock->hwts_tx_type on
 * every write instead of being clobbered.
 */
static bool qca808x_ptp_clock_domain_wanted(struct qca808x_ptp_info *clock)
{
	return clock->hwts_active || clock->pin_active || clock->perout_active ||
	       clock->pps_enabled;
}

static int qca808x_ptp_clock_domain_set(struct qca808x_ptp_info *clock, bool en)
{
	struct phy_device *phydev = clock->phydev;
	bool one_step = clock->hwts_tx_type == HWTSTAMP_TX_ONESTEP_SYNC ||
			 clock->hwts_tx_type == HWTSTAMP_TX_ONESTEP_P2P;
	int err;

	err = qca808x_ptp_enable_set(phydev, en, one_step);
	if (err)
		return err;

	if (qca81xx_ptp_clock_gated_family(phydev))
		err = qca81xx_ptp_clock_set(phydev, en);

	return err;
}

/* Enable or disable EXTTS on the PPS_IN pin.
 *
 * Called with tsreg_lock held, which qca808x_ptp_extts_work() also takes, so
 * this must never wait for the work to finish (no cancel_delayed_work_sync()).
 * Stopping relies on the work re-checking pin_active under tsreg_lock and not
 * re-arming itself once it is false.
 */
static int qca808x_ptp_ppsin_request(struct qca808x_ptp_info *clock, bool on)
{
	int err;

	err = qca81xx_ptp_ppsin_pin_config(clock->phydev, on);
	if (err)
		return err;

	/* An edge latched after the last poll of a previous session stays
	 * pending while the RTC is gated, and would be reported as the first
	 * event of this one. Its timestamp is off by the gated interval, which
	 * a PPS sink (e.g. ts2phc) turns into a bogus frequency estimate.
	 * Consume it the way qca808x_ptp_extts_work() does and drop it.
	 */
	if (on) {
		struct timespec64 ts;
		int reg;

		reg = phy_read_mmd(clock->phydev, MDIO_MMD_PCS,
				   QCA808X_PTP_INTR_STATUS);
		if (reg > 0 && (reg & QCA808X_INTR_PPS_IN))
			qca808x_ppsin_gettime(clock->phydev, &ts);
	}

	clock->pin_active = on;

	if (on)
		mod_delayed_work(system_wq, &clock->pin_work, 0);
	else
		cancel_delayed_work(&clock->pin_work);

	return 0;
}

/* The hardware PPS runs freely from the RTC, PTP_CLK_REQ_PEROUT only muxes the
 * PPS_OUT pin from GPIO to its PPS function (see qca81xx_ptp_ppsout_pin_config()).
 * Muxing it while the PPS is high emits a spurious rising edge at a random point
 * of the second, which a PPS sink (e.g. ts2phc) takes as a real edge and derives
 * a bogus frequency from.
 *
 * INT_PPS_OUT latches the positive edge of the hardware PPS, also while the pin
 * is still a GPIO. Wait for a fresh edge, then for the high phase to pass, so
 * the pin is muxed while the PPS is low.
 *
 * Only QCA8111, QEP11XXX and QCE1204 mux the pin here. On IPQ52XX the PPS is
 * always on the pin, so there is no glitch to avoid, and waiting would only
 * hold off a PPS user (e.g. ts2phc) while sinks it enabled already latch real
 * edges, which it then reads late and pairs with the wrong second.
 *
 * Called with tsreg_lock held, the wait is bounded to about 1.7 seconds. The
 * status register is read-to-clear, so a PPS_IN edge read here is reported.
 */
static int qca808x_ptp_wait_pps_edge(struct qca808x_ptp_info *clock)
{
	struct phy_device *phydev = clock->phydev;
	unsigned long timeout;
	bool stale = true;
	int reg;

	if (!qca81xx_ptp_pps_gpio_family(phydev) &&
	    !phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			    QCE1204_PHY_ID, 0x00ffffff))
		return 0;

	timeout = jiffies + msecs_to_jiffies(QCA808X_PPSOUT_EDGE_TIMEOUT_MS);
	for (;;) {
		reg = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_INTR_STATUS);
		if (reg < 0)
			return reg;

		if ((reg & QCA808X_INTR_PPS_IN) && clock->pin_active)
			qca808x_ptp_extts_report(clock);

		/* The first read only clears an edge latched at any time before */
		if (!stale && (reg & QCA808X_INTR_PPS_OUT))
			break;
		stale = false;

		if (time_after(jiffies, timeout)) {
			phydev_warn(phydev, "PPS_OUT edge not seen\n");
			return -ETIMEDOUT;
		}

		usleep_range(QCA808X_PPSOUT_POLL_US,
			     QCA808X_PPSOUT_POLL_US + USEC_PER_MSEC);
	}

	msleep(QCA808X_PPSOUT_MUX_DELAY_MS);

	return 0;
}

static int qca808x_ptp_enable(struct ptp_clock_info *ptp,
			      struct ptp_clock_request *rq, int on)
{
	struct qca808x_ptp_info *clock = container_of(ptp,
						      struct qca808x_ptp_info,
						      caps);
	int err = -EBUSY;

	phydev_dbg(clock->phydev, "[PHC] enable: type=%d on=%d\n", rq->type, on);

	clock->mii_ts.link_state(&clock->mii_ts, clock->phydev);

	mutex_lock(&clock->tsreg_lock);

	if (on) {
		err = qca808x_ptp_clock_domain_set(clock, true);
		if (err) {
			mutex_unlock(&clock->tsreg_lock);
			return err;
		}
	}

	switch (rq->type) {
	case PTP_CLK_REQ_EXTTS:
		err = qca808x_ptp_ppsin_request(clock, !!on);
		break;
	case PTP_CLK_REQ_PEROUT:
		err = on ? qca808x_ptp_wait_pps_edge(clock) : 0;
		if (!err)
			err = qca81xx_ptp_ppsout_pin_config(clock->phydev, !!on);
		if (!err)
			clock->perout_active = !!on;
		break;
	case PTP_CLK_REQ_PPS:
		/* Never wait for pps_work here, it takes tsreg_lock */
		clock->pps_enabled = !!on;
		if (on) {
			clock->pps_last_sec = 0;
			mod_delayed_work(system_wq, &clock->pps_work, 0);
		} else {
			cancel_delayed_work(&clock->pps_work);
		}
		err = 0;
		break;
	default:
		err = -EOPNOTSUPP;
		break;
	}

	/* Re-sync the shared domain after a disable, or after a failed enable
	 * that already switched it on, so it is off once nothing wants it.
	 */
	if (!on || err) {
		int sync_err = qca808x_ptp_clock_domain_set(clock,
							    qca808x_ptp_clock_domain_wanted(clock));

		if (!err)
			err = sync_err;
	}

	mutex_unlock(&clock->tsreg_lock);

	return err;
}

static int qca808x_ptp_verify(struct ptp_clock_info *ptp, unsigned int pin,
			      enum ptp_pin_function func, unsigned int chan)
{
	switch (func) {
	case PTP_PF_NONE:
	case PTP_PF_EXTTS:
	case PTP_PF_PEROUT:
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

/* Print one PPS GPIO of the PHY TLMM as "<key>=<pin> func=<f> oe=<0|1>", or
 * "<key>=none" when the PHY has no muxed PPS pin (pin < 0).
 */
static int qca808x_pps_gpio_emit(struct phy_device *phydev, char *buf, int len,
				 const char *key, int pin)
{
	bool qce1204 = phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
				      QCE1204_PHY_ID, 0x00ffffff);
	u32 val;

	if (pin < 0)
		return sysfs_emit_at(buf, len, "%s=none\n", key);

	if (qce1204)
		val = qce1204_soc_read(phydev, QCE1204_TO_TLMM_CFG_REG(pin));
	else
		val = qca81xx_soc_read(phydev, TO_TLMM_CFG_REG(pin));

	/* A failed indirect register read returns all-1s */
	if (val == 0xffffffff)
		return sysfs_emit_at(buf, len, "%s=%d func=err oe=err\n", key, pin);

	/* QCE1204 and QCA81XX TLMM share the FUNC[5:2] and OE[9] layout */
	return sysfs_emit_at(buf, len, "%s=%d func=%lu oe=%d\n", key, pin,
			     FIELD_GET(TLMM_FUNC_MASK, val),
			     !!(val & TLMM_GPIO_OE));
}

/* Read-only PPS state of the PHC, as the PTP
 * class only exposes write-only enable attributes:
 *   pps_in=on|off         PPS_IN capture (EXTTS)
 *   pps_out=on|off        PPS_OUT (PEROUT)
 *   pps=on|off            PPS events to the PPS subsystem (PTP_CLK_REQ_PPS)
 *   pps_in_gpio=...       PHY TLMM PPS_IN pin mux, see qca808x_pps_gpio_emit()
 *   pps_out_gpio=...      PHY TLMM PPS_OUT pin mux
 * The pins are only muxed by qca81xx_ptp_ppsin/ppsout_pin_config() on QCE1204,
 * QCA8111 and QEP11XXX, the PPS pins of other PHYs are reported as "none".
 */
static ssize_t pps_state_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct phy_device *phydev = to_phy_device(dev);
	struct qca808x_ptp_info *clock;
	bool pin_active, pps_enabled, perout_active;
	int pin_in = -1, pin_out = -1;
	int len;

	if (!phydev->mii_ts)
		return -ENODEV;

	clock = container_of(phydev->mii_ts, struct qca808x_ptp_info, mii_ts);

	mutex_lock(&clock->tsreg_lock);
	pin_active = clock->pin_active;
	pps_enabled = clock->pps_enabled;
	perout_active = clock->perout_active;
	mutex_unlock(&clock->tsreg_lock);

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QCE1204_PHY_ID, 0x00ffffff)) {
		pin_in = QCE1204_GPIO_PPS_IN;
		pin_out = QCE1204_GPIO_P0_PPS_OUT + (phydev->mdio.addr & 0x3);
	} else if (qca81xx_ptp_pps_gpio_family(phydev)) {
		pin_in = GPIO5_PPS_IN;
		pin_out = GPIO10_PPS_OUT;
	}

	len = sysfs_emit(buf, "pps_in=%s\n", pin_active ? "on" : "off");
	len += sysfs_emit_at(buf, len, "pps_out=%s\n", perout_active ? "on" : "off");
	len += sysfs_emit_at(buf, len, "pps=%s\n", pps_enabled ? "on" : "off");
	len += qca808x_pps_gpio_emit(phydev, buf, len, "pps_in_gpio", pin_in);
	len += qca808x_pps_gpio_emit(phydev, buf, len, "pps_out_gpio", pin_out);

	return len;
}
static DEVICE_ATTR_RO(pps_state);

/* For a 10 M link speed, the AFE_ADC does not provide a clock output.
 * Select AFE_PLL as the clock source when operating at 10 M link speed.
 */
static void qce1204_link_state(struct phy_device *phydev)
{
	u16 val = 0;

	switch (phydev->speed) {
	case SPEED_2500:
	case SPEED_1000:
	case SPEED_100:
		val = FIELD_PREP(QCA81XX_SYNCE_CLK_SEL, QCA81XX_SYNCE_SEL_AFE_ADC_CLK_0);
		break;
	case SPEED_10:
	default:
		val = FIELD_PREP(QCA81XX_SYNCE_CLK_SEL, QCA81XX_SYNCE_SEL_AFE_PLL_CLK);
		break;
	}

	/* Do not need to do divider. */
	val |= FIELD_PREP(QCA81XX_SYNCE_CLK_DIV, 0);

	phy_modify_mmd(phydev, MDIO_MMD_PMAPMD, QCA81XX_MMD1_SYNCE_CLK_CTRL,
		       QCA81XX_SYNCE_CLK_SEL | QCA81XX_SYNCE_CLK_DIV,
		       val);
}

static void qca81xx_link_state(struct phy_device *phydev)
{
	u16 reg_val, div = 0, compensation = 0;
	int ret;

	/* Enable PTP RX & TX delay compensation on the link speed 100M/1G. */
	switch (phydev->speed) {
	case SPEED_100:
	case SPEED_1000:
		compensation = QCA81XX_RX_DELAY_COMPENSATION |
			       QCA81XX_TX_DELAY_COMPENSATION;
		div = 1;
		break;
	case SPEED_2500:
		div = 1;
		break;
	case SPEED_5000:
		div = 2;
		break;
	case SPEED_10000:
		div = 4;
		break;
	default:
		return;
	}

	ret = phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA81XX_MMD3_PTP_OPTION,
			     QCA81XX_RX_DELAY_COMPENSATION | QCA81XX_TX_DELAY_COMPENSATION,
			     compensation);
	if (ret) {
		phydev_err(phydev, "configure delay compensation failed %d", ret);
		return;
	}

	reg_val = FIELD_PREP(QCA81XX_SYNCE_CLK_SEL, QCA81XX_SYNCE_SEL_AFE_ADC_CLK_0);
	reg_val |= FIELD_PREP(QCA81XX_SYNCE_CLK_DIV, div - 1);

	ret = phy_modify_mmd(phydev, MDIO_MMD_PMAPMD, QCA81XX_MMD1_SYNCE_CLK_CTRL,
			     QCA81XX_SYNCE_CLK_SEL | QCA81XX_SYNCE_CLK_DIV,
			     reg_val);
	if (ret)
		phydev_err(phydev, "configure synce failed %d", ret);
}

static void qca808x_ptp_change_notify(struct mii_timestamper *mii_ts, struct phy_device *phydev)
{
	struct qca808x_ptp_info *clock = container_of(mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);
	int ref_clk;
	u32 nsec;

	mutex_lock(&clock->tsreg_lock);

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD], QCA8111_PHY_ID, 0x00ffffff))
		qca81xx_link_state(phydev);

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QCE1204_PHY_ID, 0x00ffffff) ||
	    phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   IPQ52XX_PHY_ID, 0x00ffffff) ||
	    phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD],
			   QEP11XXX_PHY_ID, 0x00ffffff))
		qce1204_link_state(phydev);

	switch (phydev->speed) {
	case SPEED_10000:
	case SPEED_5000:
	case SPEED_2500:
		nsec = QCA808X_PTP_TICK_RATE_200M;
		ref_clk = PTP_RTC_REF_CLOCK_SYNCE;
		break;
	case SPEED_1000:
	case SPEED_100:
		nsec = QCA808X_PTP_TICK_RATE_125M;
		ref_clk = PTP_RTC_REF_CLOCK_SYNCE;
		break;
	case SPEED_10:
	default:
		nsec = QCA808X_PTP_TICK_RATE_125M;
		ref_clk = PTP_RTC_REF_CLOCK_LOCAL;
		break;
	}

	phydev_dbg(phydev, "[PHC] change_notify: speed=%d ref_clk=%d nsec_tick=%u\n",
		   phydev->speed, ref_clk, nsec);

	qca808x_ptp_rtc_reference_set(phydev, ref_clk);
	qca808x_ptp_rtc_incval_set(phydev, nsec, 0);
	mutex_unlock(&clock->tsreg_lock);
}

static int qca808x_rx_timestamp_mode_set(struct phy_device *phydev, bool embeded)
{
	int misc_data, main_data;
	int ret;

	if (embeded) {
		misc_data = QCA808X_PTP_EMBED_INGRESS_TS_EN;
		main_data = QCA808X_IPV6_EMBED_FORCE_CHECKSUM_ZERO;
	} else {
		misc_data = QCA808X_PTP_CF_FROM_PKT_EN;
		main_data = 0;
	}

	/* Enable Embed mode to get RX timestamp */
	ret = phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_MISC_CONFIG,
			     QCA808X_PTP_CF_FROM_PKT_EN | QCA808X_PTP_EMBED_INGRESS_TS_EN,
			     misc_data);
	if (ret)
		return ret;

	return phy_modify_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_MAIN_CONFIG,
			      QCA808X_PTP_TIMESTAMP_ATTACH_EN | QCA808X_IPV6_EMBED_FORCE_CHECKSUM_ZERO,
			      main_data);
}

static int qca808x_ptp_clock_mode_update(struct phy_device *phydev, int *mode)
{
	bool p2p_en, embeded;
	int val, hw_mode;

	val = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_MAIN_CONFIG);
	hw_mode = FIELD_GET(QCA808X_PTP_CLK_MODE, val);

	val = phy_read_mmd(phydev, MDIO_MMD_PCS, QCA808X_PTP_BACKUP_CONFIG);
	p2p_en = val & QCA808X_PTP_P2P_TC_EN ? true : false;

	switch (hw_mode) {
	case QCA808X_PTP_CLK_MODE_OC_TWO_STEP:
		*mode = PTP_MODE_OC_TWO_STEP;
		embeded = true;
		break;
	case QCA808X_PTP_CLK_MODE_OC_ONE_STEP:
		*mode = PTP_MODE_OC_ONE_STEP;
		embeded = false;
		break;
	case QCA808X_PTP_CLK_MODE_TC_TWO_STEP:
		*mode = p2p_en ? PTP_MODE_P2P_TC_TWO_STEP : PTP_MODE_E2E_TC_TWO_STEP;
		embeded = true;
		break;
	case QCA808X_PTP_CLK_MODE_TC_ONE_STEP:
		*mode = p2p_en ? PTP_MODE_P2P_TC_ONE_STEP : PTP_MODE_E2E_TC_ONE_STEP;
		embeded = false;
		break;
	default:
		return -EINVAL;
	}

	return qca808x_rx_timestamp_mode_set(phydev, embeded);
}

static int qca808x_hwtstamp(struct mii_timestamper *mii_ts, struct ifreq *ifr)
{
	struct qca808x_ptp_info *ptp_info = container_of(mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);
	struct phy_device *phydev = ptp_info->phydev;
	bool ptp_en = false;
	struct hwtstamp_config cfg = {0};

	if (copy_from_user(&cfg, ifr->ifr_data, sizeof(cfg)))
		return -EFAULT;

	if (cfg.tx_type < 0 || cfg.tx_type > HWTSTAMP_TX_ONESTEP_P2P)
		return -ERANGE;

	phydev_dbg(phydev, "[PHC] hwtstamp: tx_type=%d rx_filter=%d\n",
		   cfg.tx_type, cfg.rx_filter);

	ptp_info->hwts_tx_type = cfg.tx_type;
	switch (cfg.rx_filter) {
		case HWTSTAMP_FILTER_NONE:
			ptp_info->hwts_rx_type = PTP_CLASS_NONE;
			break;
		case HWTSTAMP_FILTER_PTP_V2_EVENT:
		case HWTSTAMP_FILTER_PTP_V2_SYNC:
		case HWTSTAMP_FILTER_PTP_V2_DELAY_REQ:
			ptp_info->hwts_rx_type = PTP_CLASS_L4 | PTP_CLASS_L2;
			break;
		case HWTSTAMP_FILTER_PTP_V2_L4_EVENT:
		case HWTSTAMP_FILTER_PTP_V2_L4_SYNC:
		case HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ:
			ptp_info->hwts_rx_type = PTP_CLASS_L4;
			break;
		case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:
		case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:
		case HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ:
			ptp_info->hwts_rx_type = PTP_CLASS_L2;
			break;
		default:
			break;
	}

	if (ptp_info->hwts_tx_type || ptp_info->hwts_rx_type)
		ptp_en = true;

	/* Update the PTP configs aligned with the correct link speed. */
	qca808x_ptp_change_notify(mii_ts, phydev);

	/* Drain pending timestamp interrupt status. */
	qca808x_ptp_tx_ts_ready(phydev);

	mutex_lock(&ptp_info->tsreg_lock);
	ptp_info->hwts_active = ptp_en;
	qca808x_ptp_clock_domain_set(ptp_info,
				     qca808x_ptp_clock_domain_wanted(ptp_info));
	qca808x_ptp_clock_mode_update(phydev, &ptp_info->ptp_mode);

	mutex_unlock(&ptp_info->tsreg_lock);

	return copy_to_user(ifr->ifr_data, &cfg, sizeof(cfg)) ? -EFAULT : 0;
}

static bool qca808x_rxtstamp(struct mii_timestamper *mii_ts, struct sk_buff *skb,
			     int type)
{
	struct qca808x_ptp_info *ptp_info = container_of(mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);
	struct skb_shared_hwtstamps *shhwtstamps;
	struct qca808x_ptp_cb *ptp_cb;
	struct ptp_header *header;
	struct timespec64 ts = {};
	int ptp_class;

	if (ptp_info->hwts_rx_type == PTP_CLASS_NONE)
		return false;

	/* The PTP_CLASS_NONE is passed, which indicates that the
	 * PTP class is not determined, calling ptp_classify_raw to
	 * classfy the packet.
	 */
	if (type == PTP_CLASS_NONE) {
		__skb_push(skb, ETH_HLEN);
		/* dissecting the packet content to get ptp class */
		ptp_class = ptp_classify_raw(skb);
		__skb_pull(skb, ETH_HLEN);
		if (ptp_class == PTP_CLASS_NONE) {
			/* this case should not happen, only ptp event packet passed */
			pr_err("%s: No PTP event packet received\n", __func__);
			return false;
		}
		type = ptp_class;
	}

	if ((ptp_info->hwts_rx_type & type) == PTP_CLASS_NONE)
		return false;

	header = ptp_parse_header(skb, type);

	if (((header->ver) >> 4) == QCA808X_PTP_EMBEDDED_MODE) {
		u64 ct_ns_low = FIELD_GET(GENMASK_ULL(63, 40), be64_to_cpu(header->correction));
		u64 ct_org = FIELD_GET(GENMASK_ULL(39, 0), be64_to_cpu(header->correction));

		ts.tv_nsec = header->reserved1;
		ts.tv_nsec <<= 24;
		ts.tv_nsec |= ct_ns_low;
		ts.tv_sec = be32_to_cpu(header->reserved2);

		header->ver &= 0xf;
		header->reserved1 = 0;
		header->reserved2 = 0;

		/* Low 16 bits of frac nanosecond is dropped.
		 * And high 8 bits are also dropped.
		 */
		header->correction = cpu_to_be64(FIELD_PREP(GENMASK_ULL(55, 16), ct_org));

		phydev_dbg(ptp_info->phydev,
			   "[PHC] rxtstamp(embed): [seq: %u msg_type: %u ptp_class: 0x%x ts: %llu.%09u]\n",
			   be16_to_cpu(header->sequence_id), ptp_get_msgtype(header, type), type,
			   (unsigned long long)ts.tv_sec, (u32)ts.tv_nsec);

		shhwtstamps = skb_hwtstamps(skb);
		shhwtstamps->hwtstamp = ns_to_ktime(timespec64_to_ns(&ts));
		netif_rx(skb);
	} else {
		ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
		ptp_cb->ptp_type = type;
		ptp_cb->header = header;
		skb_queue_tail(&ptp_info->rx_queue, skb);
		ptp_schedule_worker(ptp_info->ptp_clock, 0);
	}

	return true;
}

static void qca808x_txtstamp(struct mii_timestamper *mii_ts, struct sk_buff *org_skb, int type)
{
	struct qca808x_ptp_info *ptp_info = container_of(mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);
	struct qca808x_ptp_cb *ptp_cb;
	struct ptp_header *ptp_header;
	int ptp_class, msgtype;
	struct sk_buff *skb;


	/* The PTP_CLASS_NONE is passed, which indicates that the
	 * PTP class is not determined, calling ptp_classify_raw to
	 * classfy the packet.
	 */
	if (type == PTP_CLASS_NONE) {
		ptp_class = ptp_classify_raw(org_skb);
		if (ptp_class == PTP_CLASS_NONE) {
			return;
		}
		skb = skb_clone_sk(org_skb);
		if (!skb) {
			pr_err("%s: skb_clone_sk failed\n", __func__);
			return;
		}
		type = ptp_class;
	} else {
		skb = org_skb;
	}

	ptp_header = ptp_parse_header(skb, type);
	if (!ptp_header)
		goto txtstamp_out;

	msgtype = ptp_get_msgtype(ptp_header, type);

	switch (ptp_info->hwts_tx_type) {
		case HWTSTAMP_TX_ONESTEP_P2P:
			if (msgtype == PTP_MSGTYPE_PDELAY_RESP)
				goto txtstamp_out;
			fallthrough;
		case HWTSTAMP_TX_ONESTEP_SYNC:
			if (msgtype == PTP_MSGTYPE_SYNC)
				goto txtstamp_out;
			fallthrough;
		case HWTSTAMP_TX_ON:
			ptp_cb = (struct qca808x_ptp_cb *)skb->cb;
			ptp_cb->ptp_type = type;
			ptp_cb->header = ptp_header;
			ptp_cb->enqueue_time = jiffies;
			skb_shinfo(skb)->tx_flags |= SKBTX_IN_PROGRESS;
			skb_queue_tail(&ptp_info->tx_queue, skb);
			ptp_schedule_worker(ptp_info->ptp_clock, 0);
			return;
		case HWTSTAMP_TX_OFF:
		default:
			break;
	}

txtstamp_out:
	kfree_skb(skb);
	return;
}

static int qca808x_ts_info(struct mii_timestamper *mii_ts,
			   struct ethtool_ts_info *info)
{
	struct qca808x_ptp_info *ptp_info = container_of(mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);

	info->phc_index = ptp_clock_index(ptp_info->ptp_clock);
	info->so_timestamping = SOF_TIMESTAMPING_TX_HARDWARE |
				SOF_TIMESTAMPING_RX_HARDWARE |
				SOF_TIMESTAMPING_RAW_HARDWARE;
	info->tx_types = BIT(HWTSTAMP_TX_OFF) |
			 BIT(HWTSTAMP_TX_ON) |
			 BIT(HWTSTAMP_TX_ONESTEP_SYNC) |
			 BIT(HWTSTAMP_TX_ONESTEP_P2P);

	info->rx_filters = BIT(HWTSTAMP_FILTER_NONE) |
			   BIT(HWTSTAMP_FILTER_PTP_V2_EVENT);

	return 0;
}

static long qca808x_ptp_do_aux_work(struct ptp_clock_info *ptp)
{
	struct qca808x_ptp_info *ptp_info = container_of(ptp,
							 struct qca808x_ptp_info,
							 caps);
	bool reschedule;

	/* TX first: ptp4l waits for the TX timestamp with a timeout. */
	reschedule = tx_timestamp_work(ptp_info);
	rx_timestamp_work(ptp_info);

	/* Re-run immediately while TX timestamps are pending, a delay of one
	 * jiffy is 10 ms at HZ=100 which exceeds the ptp4l default timeout.
	 */
	return reschedule ? 0 : -1;
}

static int qca808x_ptp_register(struct qca808x_ptp_info *ptp_info)
{
	struct phy_device *phydev = ptp_info->phydev;

	ptp_info->caps = (struct ptp_clock_info) {
		.owner		= THIS_MODULE,
		.max_adj	= S32_MAX,
		.n_pins		= 1,
		.n_ext_ts	= 1,
		.n_per_out	= 1,
		.pps		= 1,
		.verify		= qca808x_ptp_verify,
		.gettimex64	= qca808x_ptp_gettimex,
		.settime64	= qca808x_ptp_settime,
		.adjfine	= qca808x_ptp_adjfine,
		.adjtime	= qca808x_ptp_adjtime,
		.enable		= qca808x_ptp_enable,
		.do_aux_work	= qca808x_ptp_do_aux_work,
	};

	if (phy_id_compare(phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD], IPQ52XX_PHY_ID, 0x00ffffff))
		strscpy(ptp_info->caps.name, "internal_phc", sizeof(ptp_info->caps.name));
	else
		strscpy(ptp_info->caps.name, "qca8xxx_phc", sizeof(ptp_info->caps.name));

	snprintf(ptp_info->pin.name, sizeof(ptp_info->pin.name), "RTC_SYNC");
	ptp_info->caps.pin_config = &ptp_info->pin;

	ptp_info->ptp_clock = ptp_clock_register(&ptp_info->caps,
						 &phydev->mdio.dev);

	if (IS_ERR(ptp_info->ptp_clock))
		return PTR_ERR(ptp_info->ptp_clock);

	return 0;
}

int qca808x_ptp_config_init(struct phy_device *phydev)
{
	int ret;

	/* Set rtc clock to asynchronization mode*/
	ret = qca808x_ptp_clock_incval_mode_set(phydev, false);
	if (ret)
		return ret;

	/* Set frequency to 8ns(125MHz) */
	ret = qca808x_ptp_rtc_incval_set(phydev, QCA808X_PTP_TICK_RATE_125M, 0);
	if (ret)
		return ret;

	/* Set SyncE reference clock */
	ret = qca808x_ptp_rtc_reference_set(phydev, PTP_RTC_REF_CLOCK_SYNCE);
	if (ret)
		return ret;

	/* Enable Embed mode to get RX timestamp */
	ret = qca808x_rx_timestamp_mode_set(phydev, true);
	if (ret)
		return ret;

	/* Disable SYNCE clock output, only BC/TC need to enable it. */
	ret = qca808x_ptp_clock_synce_clock_enable(phydev, false);
	if (ret)
		return ret;

	return qca81xx_ptp_pps_pin_init(phydev);
}

int qca808x_ptp_probe(struct phy_device *phydev)
{
	struct qca808x_ptp_info *ptp_info;
	int ret;

	ptp_info = devm_kzalloc(&phydev->mdio.dev, sizeof(*ptp_info), GFP_KERNEL);
	if (!ptp_info)
		return -ENOMEM;

	ptp_info->phydev = phydev;
	ptp_info->hwts_tx_type = HWTSTAMP_TX_OFF;
	ptp_info->hwts_rx_type = PTP_CLASS_NONE;
	ptp_info->mii_ts.rxtstamp = qca808x_rxtstamp;
	ptp_info->mii_ts.txtstamp = qca808x_txtstamp;
	ptp_info->mii_ts.hwtstamp = qca808x_hwtstamp;
	ptp_info->mii_ts.ts_info  = qca808x_ts_info;
	ptp_info->mii_ts.link_state = qca808x_ptp_change_notify;
	ptp_info->phydev->mii_ts = &ptp_info->mii_ts;
	INIT_LIST_HEAD(&ptp_info->list);

	skb_queue_head_init(&ptp_info->tx_queue);
	skb_queue_head_init(&ptp_info->rx_queue);
	mutex_init(&ptp_info->tsreg_lock);
	INIT_DELAYED_WORK(&ptp_info->pin_work, qca808x_ptp_extts_work);
	INIT_DELAYED_WORK(&ptp_info->pps_work, qca808x_ptp_pps_work);

	mutex_lock(&qca8xxx_phcs_lock);
	list_add_tail(&ptp_info->list, &qca8xxx_phcs);
	mutex_unlock(&qca8xxx_phcs_lock);

	ret = qca808x_ptp_register(ptp_info);
	if (ret) {
		phydev_err(phydev, "PHC register failed\n");
		return ret;
	}

	if (device_create_file(&phydev->mdio.dev, &dev_attr_pps_state))
		phydev_warn(phydev, "failed to create pps_state sysfs file\n");

	return 0;
}

void qca808x_ptp_remove(struct phy_device *phydev)
{
	struct qca808x_ptp_info *ptp_info = container_of(phydev->mii_ts,
							 struct qca808x_ptp_info,
							 mii_ts);

	/* Before anything is torn down, pps_state_show() uses ptp_info */
	device_remove_file(&phydev->mdio.dev, &dev_attr_pps_state);

	mutex_lock(&ptp_info->tsreg_lock);
	ptp_info->pin_active = false;
	ptp_info->pps_enabled = false;
	mutex_unlock(&ptp_info->tsreg_lock);
	cancel_delayed_work_sync(&ptp_info->pin_work);
	cancel_delayed_work_sync(&ptp_info->pps_work);

	if (ptp_info->ptp_clock)
		ptp_clock_unregister(ptp_info->ptp_clock);

	mutex_lock(&qca8xxx_phcs_lock);
	list_del(&ptp_info->list);
	mutex_unlock(&qca8xxx_phcs_lock);

	skb_queue_purge(&ptp_info->tx_queue);
	skb_queue_purge(&ptp_info->rx_queue);
	phydev->mii_ts = NULL;
}

static int qca808x_ptp_callback_init(struct device *dev, void *p)
{
	struct phy_device *phydev = to_phy_device(dev);
	int rv = 0;

	/* phydev is null or phydev has been initialized with ptp */
	if (!phydev || phydev->mii_ts)
		return rv;

	/* PHY PTP disabled in DT: leave mii_ts unset */
	if (of_property_present(phydev->mdio.dev.of_node, "qcom,ptp-disable")) {
		phydev_info(phydev, "PHY PTP disabled by DT\n");
		return 0;
	}

	rv = qca808x_ptp_probe(phydev);
	if (rv)
		return rv;

	return qca808x_ptp_config_init(phydev);
}

static int qca808x_ptp_callback_cleanup(struct device *dev, void *p)
{
	struct phy_device *phydev = to_phy_device(dev);

	if (phydev && phydev->mii_ts)
		qca808x_ptp_remove(phydev);

	return 0;
}

static int __init qca8xx_phc_module_init(void)
{
	struct device_driver *drv;
	int i, rv;

	for (i = 0; i < ARRAY_SIZE(qca_phy_driver_ptp_supported_names); i++) {
		drv = driver_find(qca_phy_driver_ptp_supported_names[i], &mdio_bus_type);
		if (drv) {
			rv = driver_for_each_device(drv, NULL, NULL,
						    qca808x_ptp_callback_init);
			if (rv)
				return rv;
		}
	}

	return 0;
}

static void __exit qca8xx_phc_module_exit(void)
{
	struct device_driver *drv = NULL;
	int i, rv;

	for (i = 0; i < ARRAY_SIZE(qca_phy_driver_ptp_supported_names); i++) {
		drv = driver_find(qca_phy_driver_ptp_supported_names[i], &mdio_bus_type);
		if (drv) {
			rv = driver_for_each_device(drv, NULL, NULL,
						    qca808x_ptp_callback_cleanup);

			if (rv)
				pr_err("%s with %s failed\n", __func__,
				       qca_phy_driver_ptp_supported_names[i]);
		}
	}
}

module_init(qca8xx_phc_module_init);
module_exit(qca8xx_phc_module_exit);
MODULE_DESCRIPTION("Qualcomm QCA8XXX PHC driver");
MODULE_LICENSE("Dual BSD/GPL");
