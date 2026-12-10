/*
* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
* SPDX-License-Identifier: ISC
*/

#ifndef _QCE1204_H_
#define _QCE1204_H_

#include <linux/phy.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/build_bug.h>
#include "../qca81xx/qca81xx.h"

#if IS_ENABLED(CONFIG_HWMON)
#define QCE1204_SENSORS_NUM			2
#endif

#define QCE1204_PORT_NUM			4

#define QCE1204_PHY				0x004dd190
#define QCE1204_TLMM_BASE			0x400000
#define QCE1204_TLMM_GPIO_OFFSET		0x1000
#define QCE1204_TO_TLMM_CFG_REG(pin)		(QCE1204_TLMM_BASE + QCE1204_TLMM_GPIO_OFFSET * pin)
#define QCE1204_TLMM_GPIO_PULL			GENMASK(1, 0)
#define QCE1204_TLMM_FUNC_MASK			GENMASK(5, 2)
#define QCE1204_TLMM_DRV			GENMASK(8, 6)
#define QCE1204_TLMM_GPIO_OE			BIT(9)
#define QCE1204_TLMM_LED_MODE			BIT(11)

/* GPIO_PULL field values (bits 1:0) — complete enumeration for future use */
#define QCE1204_TLMM_PULL_NO_PULL		0
#define QCE1204_TLMM_PULL_DOWN			1
#define QCE1204_TLMM_PULL_KEEPER		2
#define QCE1204_TLMM_PULL_UP			3

/* DRV_STRENGTH field values (bits 8:6) — complete enumeration for future use */
#define QCE1204_TLMM_DRV_2_MA			0
#define QCE1204_TLMM_DRV_4_MA			1
#define QCE1204_TLMM_DRV_6_MA			2
#define QCE1204_TLMM_DRV_8_MA			3
#define QCE1204_TLMM_DRV_10_MA			4
#define QCE1204_TLMM_DRV_12_MA			5
#define QCE1204_TLMM_DRV_14_MA			6
#define QCE1204_TLMM_DRV_16_MA			7

/* Sentinel: field left at hardware default, no register write for this field */
#define QCE1204_TLMM_NC				0xFF

#define QCE1204_SKU_REG				0x90607C
#define QCE1204_SKU_ID_MASK			GENMASK(23, 0)

enum qce1204_addr_offset {
	PCS0_ADDR_OFFSET = 4,
	PCS1_ADDR_OFFSET = 5,
	QCE1204_SOC_ADDR_OFFSET = 6,
};

struct qce1204_clk_data {
	struct clk *tx_clk;
	struct clk *rx_clk;
	struct clk *sys_clk;
	struct clk *tx_src_clk;
	struct clk *rx_src_clk;
	/* Reset control */
	struct reset_control *tx_reset;
	struct reset_control *rx_reset;
	struct reset_control *sys_reset;
};

struct qce1204_priv {
	struct qce1204_clk_data clk_data;
#if IS_ENABLED(CONFIG_HWMON)
	struct device *hwmon_dev;
	long temp_warn_mdeg[QCE1204_SENSORS_NUM];
	long temp_crit_mdeg[QCE1204_SENSORS_NUM];
	bool temp_shutdown_latched;
	/*
	 * Per-channel monitoring switch, exported as tempX_enable.  Channel 0
	 * is the central sensor shared by the whole package, channel 1 this
	 * port's own remote sensor.  When false, tempX_input returns -ENODATA
	 * and qce1204_thermal_check() skips that channel.  Written under
	 * qce1204_shared_priv.temp_lock; read from the hwmon path without it,
	 * where being one poll stale is harmless.
	 */
	bool temp_monitor_en[QCE1204_SENSORS_NUM];
	/*
	 * Set once this port has dropped its TSENS references, so that a
	 * tempX_enable write arriving before the hwmon device is unregistered
	 * cannot record them again.  Guarded by the same temp_lock.
	 */
	bool temp_removing;
#endif
};

/* Clock type index for each channel */
enum qce1204_clk_type {
	QCE1204_CLK_GMII_TX = 0,
	QCE1204_CLK_GMII_RX,
	QCE1204_CLK_XGMII_TX,
	QCE1204_CLK_XGMII_RX,
	QCE1204_CLK_TYPE_MAX
};

/* Per-channel clocks and resets */
struct qce1204_channel_clk {
	struct clk *clks[QCE1204_CLK_TYPE_MAX];
	struct reset_control *resets[QCE1204_CLK_TYPE_MAX];
};

struct qce1204_shared_clk_data {
	struct qce1204_channel_clk channels[QCE1204_PORT_NUM];
	struct clk *pcs_sys_clk;
	struct clk *ahb_clk;
	struct clk *tx_parent;
	struct clk *rx_parent;
	struct reset_control *pcs_sys_reset;
	struct reset_control *xpcs_reset;
};

enum qce1204_sku_id {
	QCE1204_SKU_QCE1204 = 0x3450e1,
	QCE1204_SKU_QCE2204 = 0x3460e1,
	QCE1204_SKU_QCE2224 = 0x3470e1,
	QCE1204_SKU_QCE1224 = 0x3750e1,
};

struct qce1204_sku_info {
	const char *name;
	bool ptp;
	bool macsec;
	bool p3p4_2p5g;
};

struct qce1204_shared_priv {
	struct qce1204_sku_info sku;
	struct qce1204_shared_clk_data shared_clk_data;
	phy_interface_t package_mode;
	atomic_t ppsin_refcount;   /* PPS_IN GPIO refcount (all ports of one chip) */
	/* protects port_hibernation[], port_active, pcs_assert and probe_complete */
	struct mutex pcs_lock;
	u8 port_active;            /* bitmask of ports that completed probe, bit i = port i */
	/*
	 * Number of ports configured in DTS for this package (1-QCE1204_PORT_NUM).
	 * Written once in qce1204_phy_probe(), inside the phy_package_probe_once()
	 * guard, before any other port has joined the package.
	 */
	u8 num_active_ports;
	/*
	 * Set under pcs_lock once all num_active_ports have set their port_active
	 * bit; never cleared (one-shot).  Guards premature PCS assertion during
	 * the initial probe sequence.
	 */
	bool probe_complete;
	/*
	 * One-shot latch: set when the PCS power saving was suppressed because
	 * probe_complete is unset, so the warning is emitted only once per
	 * package instead of on every read_status poll.
	 */
	bool incomplete_warned;
	/* per-port hibernation state, indexed by (mdio.addr - shared->addr) */
	bool port_hibernation[QCE1204_PORT_NUM];
	bool pcs_assert;           /* current PCS ANA soft-reset state (true = asserted) */
#if IS_ENABLED(CONFIG_HWMON)
	u64 tem_base_code;
	/* protects temp_central_ports, temp_slot_mask and the ports' temp_monitor_en */
	struct mutex temp_lock;
	/*
	 * Bitmask of ports that still want the central sensor, bit i = port i.
	 * All four ports read that one sensor, so its enable bit may only be
	 * cleared once every port has opted out.
	 */
	u8 temp_central_ports;
	/*
	 * Enabled remote sensor slots, bit n = slot n (1-4), each owned by the
	 * PHY on that channel.
	 */
	u8 temp_slot_mask;
#endif
};

/*
 * The MACsec module reads the SKU via a read-only shadow struct cast from
 * phydev->shared->priv, which requires sku to be the first member. Enforce it.
 */
static_assert(offsetof(struct qce1204_shared_priv, sku) == 0,
	      "qce1204_shared_priv.sku must stay the first member (MACsec shadow struct)");

#define QCE1204_GPIO0_FUNC_PHY_INT		1

#define QCE1204_GPIO1_FUNC_P0_LED_0		1
#define QCE1204_GPIO2_FUNC_P1_LED_0		1
#define QCE1204_GPIO3_FUNC_P2_LED_0		1
#define QCE1204_GPIO4_FUNC_P3_LED_0		1

#define QCE1204_GPIO5_FUNC_P0_LED_2		2
#define QCE1204_GPIO6_FUNC_P1_LED_2		2
#define QCE1204_GPIO7_FUNC_P2_LED_2		3
#define QCE1204_GPIO8_FUNC_P3_LED_2		3

#define QCE1204_GPIO9_FUNC_P0_LED_1		3
#define QCE1204_GPIO15_FUNC_P1_LED_1		1
#define QCE1204_GPIO16_FUNC_P2_LED_1		1
#define QCE1204_GPIO17_FUNC_P3_LED_1		1

u32 __qce1204_soc_read(struct phy_device *phydev, u32 reg);
void __qce1204_soc_write(struct phy_device *phydev, u32 reg, u32 val);
int __qce1204_soc_modify(struct phy_device *phydev, u32 reg,
	u32 mask, u32 set);
u32 qce1204_soc_read(struct phy_device *phydev, u32 reg);
int qce1204_soc_modify(struct phy_device *phydev, u32 reg,
	u32 mask, u32 set);
int qce1204_phy_channel_get(struct phy_device *phydev);
int qce1204_phy_soft_reset(struct phy_device *phydev);
int qce1204_phy_config_aneg(struct phy_device *phydev);
int qce1204_phy_probe(struct phy_device *phydev);
void qce1204_phy_remove(struct phy_device *phydev);
int qce1204_phy_config_init(struct phy_device *phydev);
int qce1204_phy_read_status(struct phy_device *phydev);
#if IS_ENABLED(CONFIG_HWMON)
#define QCE1204_THERMAL_HYSTERESIS_MDEG		5000	/* 5C, mirrors QCA81XX_THERMAL_HYSTERESIS_MDEG */
int qce1204_hwmon_hw_init_once(struct phy_device *phydev);
int qce1204_hwmon_hw_init(struct phy_device *phydev);
int qce1204_hwmon_probe(struct phy_device *phydev);
void qce1204_hwmon_remove(struct phy_device *phydev);
void qce1204_thermal_check(struct phy_device *phydev);
#endif

struct ipq52xx_phy_priv {
	void __iomem *ldo_bias_reg;	/* TCSR_GPHY_LDO_BIAS_EN */
	struct clk *rx_clk;
	struct clk *tx_clk;
	struct clk *raw_clk;
	/* Reset controls */
	struct reset_control *rx_reset;
	struct reset_control *tx_reset;
	struct reset_control *sys_reset;
};

int ipq52xx_phy_probe(struct phy_device *phydev);
void ipq52xx_phy_remove(struct phy_device *phydev);
int ipq52xx_phy_config_init(struct phy_device *phydev);
int ipq52xx_phy_read_status(struct phy_device *phydev);

#define QEP11XXX_MODE_CTRL_MASK (GENMASK(12, 7) | GENMASK(5, 4))
#define QEP11XXX_SGMII_MODE		0x400
#define QEP11XXX_SGMII_PLUS_MODE	0x800
#define QEP11XXX_SGMII_PHY_MODE	0x10
#define QEP11XXX_PCS_MMD1_GMII_DATAPASS_SEL	0x180
#define QEP11XXX_DATAPASS_MASK		BIT(0)
#define QEP11XXX_DATAPASS_SGMII	0x0
#define QEP11XXX_PCS_MMD1_CHANNEL0_CFG		0x120
#define QEP11XXX_FORCE_SPEED_MASK	0xe
#define QEP11XXX_AUTONEG_ENABLE	0x0
#define QEP11XXX_ADAPTER_EN_MASK	BIT(11)
#define QEP11XXX_ADAPTER_EN		0x800
#define QEP11XXX_ADAPTER_DIS		0
#define QEP11XXX_PCS_MMD1_IPG_CFG		0x18c
#define QEP11XXX_IPG_TUNE_EN_MASK		BIT(4)
#define QEP11XXX_IPG_TUNE_EN		0x10
#define QEP11XXX_IPG_TUNE_DIS		0
#define QEP11XXX_SGMII_MSLDO_0	0xc9
#define QEP11XXX_SGMII_PLUS_MSLDO_0	0xcb
#define QEP11XXX_MSLDO_1	0x7f2b

#define QEP11XXX_MMD7_RGMII_OUT_CTRL		0x901c
#define QEP11XXX_RGMII_OUT_EN			0x24
#define QEP11XXX_DEBUG_RGMII_MODE_CTRL		0x12
#define QEP11XXX_RGMII_MODE_EN			BIT(3)
#define QEP11XXX_DEBUG_RGMII_RX_CTRL		0xd
#define QEP11XXX_RGMII_RX_CLK_DLY_EN_MASK	GENMASK(6, 5)
#define QEP11XXX_RGMII_RX_CLK_DLY_EN		0x40
#define QEP11XXX_DEBUG_RGMII_TX_CTRL		0
#define QEP11XXX_RGMII_TX_CLK_DLY_EN		BIT(0)

int qep11xxx_phy_read_status(struct phy_device *phydev);
int qep11xxx_phy_config_init(struct phy_device *phydev);
int qep11xxx_phy_probe(struct phy_device *phydev);
#endif /* _QCE1204_H_ */
