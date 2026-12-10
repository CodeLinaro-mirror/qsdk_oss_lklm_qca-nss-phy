/*
* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
* SPDX-License-Identifier: ISC
*/

#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/ctype.h>
#include "qce1204.h"

#define QCE1204_TEMP_WARN_DEFAULT_MDEG	120000	/* 120C */
#define QCE1204_TEMP_CRIT_DEFAULT_MDEG	140000	/* 140C */
#define QCE1204_TEMP_MIN_MDEG		40000	/* 40C: reject implausibly low thresholds */
#define QCE1204_TEMP_MAX_VALID_MDEG	200000	/* 200C: sensor reading is unreliable above this */

#define QCE1204_VDD4BLOW_EN					0x902038
#define QCE1204_POWER_DOWN					BIT(2)
#define QCE1204_POWER_EN					BIT(3)
#define QCE1204_QFPROM_BLOW_TIMER				0x90203C
#define QCE1204_BELOW_TIMER_MASK				GENMASK(11, 0)
#define QCE1204_BELOW_TIMER_10US				0x190
#define QCE1204_QFPROM_RAW_CALIBRATION_ROW6_MSB			0x90005C
#define QCE1204_TSENSOR_BASE_CODE_120C				GENMASK(19, 10)
#define QCE1204_TSENSOR_BASE_CODE_30C				GENMASK(9, 0)
#define QCE1204_TSENSOR0_OFFSET					GENMASK(23, 20)
#define QCE1204_QFPROM_RAW_CALIBRATION_ROW7_LSB			0x900060
#define QCE1204_TSENSOR1_OFFSET					GENMASK(3, 0)
#define QCE1204_TSENSOR_CAL_RESULT_MASK				GENMASK(22, 20)
#define QCE1204_TSENSOR_CAL_RESULT_DONE				0x3
#define QCE1204_TSENS_0_CONVERSION				0x920060
#define QCE1204_CZERO_MASK					GENMASK(9, 0)
#define QCE1204_SLOPE_MASK					GENMASK(22, 10)
#define QCE1204_TSENS_CTRL					0x920004
#define QCE1204_TSENS_GLOBAL_EN					BIT(0)
#define QCE1204_TSENSORS_EN					GENMASK(7, 3)
/* Sensor slot 0 is the central sensor shared by the package, 1-4 the remote
 * sensor of PHY channel 1-4.  Slot n owns QCE1204_TSENSORS_EN bit
 * QCE1204_TSENS_SLOT_SHIFT + n.
 */
#define QCE1204_TSENS_SLOT_SHIFT				3
#define QCE1204_TSENS_SLOT_CENTRAL				0
#define QCE1204_TSENS_SLOT_NUM					5
/* hwmon channel of the central sensor, i.e. temp1.  A separate numbering from
 * the hardware slots above: channel 1 is this port's own remote sensor,
 * whatever slot that is.
 */
#define QCE1204_HWMON_CH_CENTRAL				0
#define QCE1204_TSENS_0_STATUS					0x9300A0
#define QCE1204_LAST_TEMP_MASK					GENMASK(11, 0)
#define QCE1204_CZERO_DEFAULT					0x161
#define QCE1204_SLOPE_DEFAULT					0xcdb

static umode_t qce1204_hwmon_is_visible(const void *data,
	enum hwmon_sensor_types type, u32 attr, int channel)
{
	if (type != hwmon_temp)
		return 0;

	if (attr == hwmon_temp_input)
		return 0444;

	if (attr == hwmon_temp_max || attr == hwmon_temp_crit ||
	    attr == hwmon_temp_enable)
		return 0644;

	return 0;
}

/*
 * The sensor enable bits are consecutive from QCE1204_TSENS_SLOT_SHIFT, which
 * is what lets a slot bitmap be shifted into place wholesale.
 */
static_assert((GENMASK(QCE1204_TSENS_SLOT_NUM - 1, 0) << QCE1204_TSENS_SLOT_SHIFT)
	      == QCE1204_TSENSORS_EN,
	      "TSENSORS_EN must stay QCE1204_TSENS_SLOT_NUM consecutive bits from SLOT_SHIFT");

/*
 * qce1204_hwmon_tsens_apply() - program the package TSENS_CTRL from the
 * enabled-slot bookkeeping in @shared_priv.
 *
 * The central sensor's bit stays set as long as any port still wants it, while
 * each remote sensor's bit follows its owning PHY alone.  TSENS_GLOBAL_EN
 * follows the sensor bits.
 *
 * Caller must hold temp_lock.
 */
static void qce1204_hwmon_tsens_apply(struct phy_device *phydev,
	struct qce1204_shared_priv *shared_priv)
{
	u32 sensors_en;
	u8 slots;

	slots = shared_priv->temp_slot_mask;
	if (shared_priv->temp_central_ports)
		slots |= BIT(QCE1204_TSENS_SLOT_CENTRAL);

	sensors_en = (u32)slots << QCE1204_TSENS_SLOT_SHIFT;

	qce1204_soc_modify(phydev, QCE1204_TSENS_CTRL,
			   QCE1204_TSENS_GLOBAL_EN | QCE1204_TSENSORS_EN,
			   sensors_en ? (QCE1204_TSENS_GLOBAL_EN | sensors_en) : 0);
	if (sensors_en)
		/* Let a newly enabled sensor finish a conversion before a read */
		usleep_range(1000, 2000);
}

/*
 * qce1204_hwmon_monitor_set() - flip one channel's monitoring on this port and
 * refresh the package TSENS state accordingly.
 */
static int qce1204_hwmon_monitor_set(struct phy_device *phydev, int sensor_id,
	bool enable)
{
	struct phy_package_shared *shared = phydev->shared;
	struct qce1204_priv *priv = phydev->priv;
	struct qce1204_shared_priv *shared_priv;
	u8 port_idx;
	u32 slot;

	if (!shared)
		return -EINVAL;

	shared_priv = (struct qce1204_shared_priv *)shared->priv;
	if (!shared_priv)
		return -EINVAL;

	port_idx = phydev->mdio.addr - shared->addr;
	if (port_idx >= QCE1204_PORT_NUM)
		return -EINVAL;

	slot = qce1204_phy_channel_get(phydev);
	if (slot < 1 || slot > QCE1204_PORT_NUM)
		return -EINVAL;

	mutex_lock(&shared_priv->temp_lock);
	if (priv->temp_removing) {
		mutex_unlock(&shared_priv->temp_lock);
		return -ENODEV;
	}

	if (priv->temp_monitor_en[sensor_id] == enable) {
		mutex_unlock(&shared_priv->temp_lock);
		return 0;
	}

	/*
	 * qce1204_thermal_check() reads temp_monitor_en without temp_lock, so
	 * the sensor is switched on in hardware before the flag that lets it
	 * be polled, and switched off only after that flag is cleared.  A poll
	 * therefore never reads a sensor that was never started.  A poll already
	 * past the flag check may still complete against a sensor just stopped;
	 * that sample is taken as-is, so a disable takes effect from the next
	 * round rather than the one in flight.
	 */
	if (enable) {
		if (sensor_id == QCE1204_HWMON_CH_CENTRAL)
			shared_priv->temp_central_ports |= BIT(port_idx);
		else
			shared_priv->temp_slot_mask |= BIT(slot);

		qce1204_hwmon_tsens_apply(phydev, shared_priv);
		priv->temp_monitor_en[sensor_id] = true;
	} else {
		priv->temp_monitor_en[sensor_id] = false;

		if (sensor_id == QCE1204_HWMON_CH_CENTRAL)
			shared_priv->temp_central_ports &= ~BIT(port_idx);
		else
			shared_priv->temp_slot_mask &= ~BIT(slot);

		qce1204_hwmon_tsens_apply(phydev, shared_priv);
	}
	mutex_unlock(&shared_priv->temp_lock);

	return 0;
}

static long qce1204_hwmon_temp_read(struct phy_device *phydev, int sensor_id)
{
	u32 phy_data0 = 0, phy_data1 = 0, slope = 0, index = 0;
	long code = 0, czero = 0, temp = 0;

	if (sensor_id >= QCE1204_SENSORS_NUM)
		return -EOPNOTSUPP;
	index = qce1204_phy_channel_get(phydev);
	phy_lock_mdio_bus(phydev);
	if (sensor_id == 0) {
		phy_data0 = __qce1204_soc_read(phydev, QCE1204_TSENS_0_STATUS);
		phy_data1 = __qce1204_soc_read(phydev, QCE1204_TSENS_0_CONVERSION);
	} else {
		phy_data0 = __qce1204_soc_read(phydev, QCE1204_TSENS_0_STATUS + 4 * index);
		phy_data1 = __qce1204_soc_read(phydev, QCE1204_TSENS_0_CONVERSION + 4 * index);
	}
	code = phy_data0 & QCE1204_LAST_TEMP_MASK;
	czero = phy_data1 & QCE1204_CZERO_MASK;
	slope = (phy_data1 & QCE1204_SLOPE_MASK) >> 10;
	/* slope = 921600/diff_90c encodes 0.1°C per ADC code × 1024;
	 * multiply by 100 to convert to milli-Celsius as hwmon requires. */
	temp = (code - czero) * slope >> 10;
	phy_unlock_mdio_bus(phydev);

	temp *= 100;
	/* A failed indirect register read returns all-1s, which decodes into
	 * a bogus but in-range temperature; clamp it to 0. Negative values
	 * are legitimate sub-zero Celsius readings and are left untouched.
	 */
	if (temp > QCE1204_TEMP_MAX_VALID_MDEG)
		temp = 0;

	return temp;
}

static int qce1204_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
	u32 attr, int sensor_id, long *value)
{
	struct phy_device *phydev = dev_get_drvdata(dev);
	struct qce1204_priv *priv;

	if (!phydev)
		return -EINVAL;
	priv = phydev->priv;
	if (!priv)
		return -EINVAL;
	if (type != hwmon_temp)
		return -EOPNOTSUPP;
	if (sensor_id >= QCE1204_SENSORS_NUM)
		return -EOPNOTSUPP;

	switch (attr) {
	case hwmon_temp_input:
		if (!priv->temp_monitor_en[sensor_id])
			return -ENODATA;
		*value = qce1204_hwmon_temp_read(phydev, sensor_id);
		break;
	case hwmon_temp_max:
		*value = priv->temp_warn_mdeg[sensor_id];
		break;
	case hwmon_temp_crit:
		*value = priv->temp_crit_mdeg[sensor_id];
		break;
	case hwmon_temp_enable:
		*value = priv->temp_monitor_en[sensor_id];
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int qce1204_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
	u32 attr, int sensor_id, long value)
{
	struct phy_device *phydev = dev_get_drvdata(dev);
	struct qce1204_priv *priv;

	if (!phydev)
		return -EINVAL;
	priv = phydev->priv;
	if (!priv)
		return -EINVAL;
	if (type != hwmon_temp)
		return -EOPNOTSUPP;
	if (sensor_id >= QCE1204_SENSORS_NUM)
		return -EOPNOTSUPP;

	switch (attr) {
	case hwmon_temp_max:
		/* Enforce crit - warn >= HYSTERESIS so the recovery band always
		 * clears the warn threshold, preventing oscillation near warn.
		 */
		if (value < QCE1204_TEMP_MIN_MDEG ||
		    value > priv->temp_crit_mdeg[sensor_id] - QCE1204_THERMAL_HYSTERESIS_MDEG)
			return -EINVAL;
		priv->temp_warn_mdeg[sensor_id] = value;
		break;
	case hwmon_temp_crit:
		if (value < QCE1204_TEMP_MIN_MDEG ||
		    value < priv->temp_warn_mdeg[sensor_id] + QCE1204_THERMAL_HYSTERESIS_MDEG)
			return -EINVAL;
		priv->temp_crit_mdeg[sensor_id] = value;
		break;
	case hwmon_temp_enable:
		if (value != 0 && value != 1)
			return -EINVAL;
		return qce1204_hwmon_monitor_set(phydev, sensor_id, value);
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static const struct hwmon_ops qce1204_hwmon_ops = {
	.is_visible = qce1204_hwmon_is_visible,
	.read = qce1204_hwmon_read,
	.write = qce1204_hwmon_write,
};

static u32 qce1204_hwmon_chip_config[] = {
	HWMON_C_REGISTER_TZ,
	0,
};

static const struct hwmon_channel_info qce1204_hwmon_chip = {
	.type = hwmon_chip,
	.config = qce1204_hwmon_chip_config,
};

static u32 qce1204_hwmon_temp_config[] = {
	HWMON_T_INPUT | HWMON_T_MAX | HWMON_T_CRIT | HWMON_T_ENABLE,
	HWMON_T_INPUT | HWMON_T_MAX | HWMON_T_CRIT | HWMON_T_ENABLE,
	0,
};

static const struct hwmon_channel_info qce1204_hwmon_temp = {
	.type = hwmon_temp,
	.config = qce1204_hwmon_temp_config,
};

static const struct hwmon_channel_info * qce1204_hwmon_info[] = {
	&qce1204_hwmon_chip,
	&qce1204_hwmon_temp,
	NULL,
};

static const struct hwmon_chip_info qce1204_hwmon_chip_info = {
	.ops = &qce1204_hwmon_ops,
	.info = qce1204_hwmon_info,
};

/**
 * qce1204_hwmon_parse_calibration - Parse calibration data and calculate slope
 * @phydev: PHY device
 * @tem_base_code: Temperature base code from QFPROM
 * @slope: Output parameter for calculated slope
 *
 * Returns: 0 on success, negative error code on failure
 */
static int qce1204_hwmon_parse_calibration(struct phy_device *phydev,
					    u64 tem_base_code, u32 *slope)
{
	u32 base_code_30c, base_code_120c, cal_result;

	cal_result = ((u32)tem_base_code & QCE1204_TSENSOR_CAL_RESULT_MASK) >> 20;
	if (cal_result != QCE1204_TSENSOR_CAL_RESULT_DONE) {
		*slope = QCE1204_SLOPE_DEFAULT;
		return 0;
	}

	base_code_30c = (u32)(tem_base_code >> 32) & QCE1204_TSENSOR_BASE_CODE_30C;
	base_code_120c = ((u32)(tem_base_code >> 32) & QCE1204_TSENSOR_BASE_CODE_120C) >> 10;

	if (base_code_120c <= base_code_30c) {
		phydev_err(phydev, "Invalid calibration data: base_code_120c=%u, base_code_30c=%u\n",
			   base_code_120c, base_code_30c);
		return -EINVAL;
	}

	*slope = 921600 / (base_code_120c - base_code_30c);
	return 0;
}

/**
 * qce1204_hwmon_get_tsensor_offset - Get temperature sensor offset
 * @tem_base_code: Temperature base code from QFPROM
 * @sensor_index: Sensor index (0 for SOC, 1-4 for PHY)
 *
 * Returns: Temperature sensor offset value
 */
static u32 qce1204_hwmon_get_tsensor_offset(u64 tem_base_code, u32 sensor_index)
{
	u32 cal_result;

	cal_result = ((u32)tem_base_code & QCE1204_TSENSOR_CAL_RESULT_MASK) >> 20;
	if (cal_result != QCE1204_TSENSOR_CAL_RESULT_DONE)
		return 0;

	if (sensor_index == 0) {
		/* SOC sensor offset from MSB */
		return ((u32)(tem_base_code >> 32) & QCE1204_TSENSOR0_OFFSET) >> 20;
	} else {
		/* PHY sensor offset from LSB, index 1-4 */
		u32 shift = (sensor_index - 1) * 4;
		return ((u32)tem_base_code >> shift) & QCE1204_TSENSOR1_OFFSET;
	}
}

/**
 * qce1204_hwmon_calculate_czero - Calculate czero value
 * @phydev: PHY device
 * @tem_base_code: Temperature base code from QFPROM
 * @sensor_index: Sensor index (0 for SOC, 1-4 for PHY)
 * @czero_out: Output parameter for calculated czero value
 *
 * Returns: always 0; falls back to QCE1204_CZERO_DEFAULT on invalid data
 */
static int qce1204_hwmon_calculate_czero(struct phy_device *phydev,
					 u64 tem_base_code, u32 sensor_index,
					 u32 *czero_out)
{
	u32 base_code_30c, base_code_120c, base_code_diff_90c;
	u32 tsens_offset, cal_result, base_sum, adjustment;

	*czero_out = QCE1204_CZERO_DEFAULT;

	cal_result = ((u32)tem_base_code & QCE1204_TSENSOR_CAL_RESULT_MASK) >> 20;
	if (cal_result != QCE1204_TSENSOR_CAL_RESULT_DONE)
		return 0;

	base_code_30c = (u32)(tem_base_code >> 32) & QCE1204_TSENSOR_BASE_CODE_30C;
	base_code_120c = ((u32)(tem_base_code >> 32) & QCE1204_TSENSOR_BASE_CODE_120C) >> 10;
	if (base_code_30c > base_code_120c) {
		phydev_warn(phydev, "base_code_120c (%u) should be more than base_code_30c (%u)\n",
			    base_code_120c, base_code_30c);
		return 0;
	}
	base_code_diff_90c = base_code_120c - base_code_30c;

	tsens_offset = qce1204_hwmon_get_tsensor_offset(tem_base_code, sensor_index);

	base_sum = base_code_30c + tsens_offset;
	/* Extrapolate 30 degrees back from base_code_30c to reach 0°C: diff_90c/3 == diff_30c */
	adjustment = base_code_diff_90c / 3;
	if (adjustment > base_sum) {
		phydev_warn(phydev, "czero underflow: base_sum=%u adjustment=%u\n",
			    base_sum, adjustment);
		return 0;
	}

	*czero_out = base_sum - adjustment;
	return 0;
}

int qce1204_hwmon_hw_init_once(struct phy_device *phydev)
{
	struct phy_package_shared *shared = phydev->shared;
	struct qce1204_shared_priv *priv;
	u32 slope, czero, msb, lsb;
	int ret;

	if (!shared)
		return -EINVAL;

	priv = (struct qce1204_shared_priv *)shared->priv;
	if (!priv)
		return -EINVAL;

	/* Configure the ready time of QFPROM as 10us */
	qce1204_soc_modify(phydev, QCE1204_QFPROM_BLOW_TIMER,
			   QCE1204_BELOW_TIMER_MASK, QCE1204_BELOW_TIMER_10US);

	/* Enable power for QFPROM read */
	qce1204_soc_modify(phydev, QCE1204_VDD4BLOW_EN,
			   QCE1204_POWER_DOWN | QCE1204_POWER_EN,
			   QCE1204_POWER_EN);
	mdelay(1);

	/* Read calibration data from QFPROM */
	msb = qce1204_soc_read(phydev, QCE1204_QFPROM_RAW_CALIBRATION_ROW6_MSB);
	lsb = qce1204_soc_read(phydev, QCE1204_QFPROM_RAW_CALIBRATION_ROW7_LSB);
	priv->tem_base_code = ((u64)msb << 32) | lsb;

	/* Disable power after reading */
	qce1204_soc_modify(phydev, QCE1204_VDD4BLOW_EN,
			   QCE1204_POWER_DOWN | QCE1204_POWER_EN,
			   QCE1204_POWER_DOWN);

	/* Parse calibration data and calculate slope */
	ret = qce1204_hwmon_parse_calibration(phydev, priv->tem_base_code, &slope);
	if (ret)
		return ret;

	/* Calculate czero for SOC sensor (index 0) */
	qce1204_hwmon_calculate_czero(phydev, priv->tem_base_code, 0, &czero);

	/* Configure SOC temperature sensor */
	qce1204_soc_modify(phydev, QCE1204_TSENS_0_CONVERSION,
			   QCE1204_CZERO_MASK | QCE1204_SLOPE_MASK,
			   czero | (slope << 10));

	mutex_lock(&priv->temp_lock);
	qce1204_hwmon_tsens_apply(phydev, priv);
	mutex_unlock(&priv->temp_lock);

	return 0;
}

int qce1204_hwmon_hw_init(struct phy_device *phydev)
{
	struct phy_package_shared *shared = phydev->shared;
	struct qce1204_shared_priv *priv;
	u32 slope, czero, index;
	int ret;

	if (!shared)
		return -EINVAL;

	priv = (struct qce1204_shared_priv *)shared->priv;
	if (!priv)
		return -EINVAL;

	/* Get PHY channel index */
	index = qce1204_phy_channel_get(phydev);
	if (index < 1 || index > 4) {
		phydev_err(phydev, "Invalid PHY channel index: %u\n", index);
		return -EINVAL;
	}

	/* Parse calibration data and calculate slope */
	ret = qce1204_hwmon_parse_calibration(phydev, priv->tem_base_code, &slope);
	if (ret)
		return ret;

	/* Calculate czero for PHY sensor */
	qce1204_hwmon_calculate_czero(phydev, priv->tem_base_code, index, &czero);

	/* Configure PHY temperature sensor */
	qce1204_soc_modify(phydev, QCE1204_TSENS_0_CONVERSION + index * 4,
			   QCE1204_CZERO_MASK | QCE1204_SLOPE_MASK,
			   czero | (slope << 10));

	/*
	 * Re-sync TSENS_CTRL with the bookkeeping on every port's config_init,
	 * not just the package-wide one: a port that joins the package after
	 * qce1204_hwmon_hw_init_once() has already run would otherwise have
	 * its slot recorded as enabled while its enable bit stays clear.
	 */
	mutex_lock(&priv->temp_lock);
	qce1204_hwmon_tsens_apply(phydev, priv);
	mutex_unlock(&priv->temp_lock);

	return 0;
}

/**
 * qce1204_sanitize_hwmon_name - Sanitize device name for hwmon
 * @name: Input device name string
 *
 * Remove non-alphanumeric characters from device name in-place.
 * This is required for hwmon device registration.
 */
static void qce1204_sanitize_hwmon_name(char *name)
{
	char *src = name;
	char *dst = name;

	while (*src) {
		if (isalnum(*src))
			*dst++ = *src;
		src++;
	}
	*dst = '\0';
}

int qce1204_hwmon_probe(struct phy_device *phydev)
{
	struct phy_package_shared *shared = phydev->shared;
	struct qce1204_priv *priv = phydev->priv;
	struct device *dev = &phydev->mdio.dev;
	struct qce1204_shared_priv *shared_priv;
	char *hwmon_name;
	u8 port_idx;
	int i;

	if (!shared)
		return -EINVAL;

	shared_priv = (struct qce1204_shared_priv *)shared->priv;
	if (!shared_priv)
		return -EINVAL;

	port_idx = phydev->mdio.addr - shared->addr;
	if (port_idx >= QCE1204_PORT_NUM)
		return -EINVAL;

	hwmon_name = devm_kstrdup(dev, dev_name(dev), GFP_KERNEL);
	if (!hwmon_name)
		return -ENOMEM;

	qce1204_sanitize_hwmon_name(hwmon_name);

	/* Initialize thresholds before hwmon registration so thermal_check()
	 * never sees zero-valued thresholds even if registration fails.
	 */
	for (i = 0; i < QCE1204_SENSORS_NUM; i++) {
		priv->temp_warn_mdeg[i] = QCE1204_TEMP_WARN_DEFAULT_MDEG;
		priv->temp_crit_mdeg[i] = QCE1204_TEMP_CRIT_DEFAULT_MDEG;
	}
	priv->temp_shutdown_latched = false;

	/*
	 * Every channel starts enabled, matching the TSENS state that
	 * qce1204_hwmon_hw_init_once() programs at config_init time.
	 */
	mutex_lock(&shared_priv->temp_lock);
	for (i = 0; i < QCE1204_SENSORS_NUM; i++)
		priv->temp_monitor_en[i] = true;
	shared_priv->temp_central_ports |= BIT(port_idx);
	shared_priv->temp_slot_mask |= BIT(qce1204_phy_channel_get(phydev));
	mutex_unlock(&shared_priv->temp_lock);

	priv->hwmon_dev = devm_hwmon_device_register_with_info(dev, hwmon_name,
							       phydev, &qce1204_hwmon_chip_info, NULL);
	if (IS_ERR(priv->hwmon_dev))
		return PTR_ERR(priv->hwmon_dev);

	return 0;
}

/*
 * qce1204_hwmon_remove() - drop this port from the package TSENS bookkeeping.
 *
 * The central sensor keeps converting for whichever ports are left, while this
 * port's own remote sensor is switched off with it.
 */
void qce1204_hwmon_remove(struct phy_device *phydev)
{
	struct phy_package_shared *shared = phydev->shared;
	struct qce1204_priv *priv = phydev->priv;
	struct qce1204_shared_priv *shared_priv;
	u8 port_idx;
	u32 slot;
	int i;

	if (!shared)
		return;

	shared_priv = (struct qce1204_shared_priv *)shared->priv;
	if (!shared_priv)
		return;

	port_idx = phydev->mdio.addr - shared->addr;
	if (port_idx >= QCE1204_PORT_NUM)
		return;

	slot = qce1204_phy_channel_get(phydev);
	if (slot < 1 || slot > QCE1204_PORT_NUM)
		return;

	mutex_lock(&shared_priv->temp_lock);
	priv->temp_removing = true;
	/* Keep tempX_input returning -ENODATA for the sensors just dropped */
	for (i = 0; i < QCE1204_SENSORS_NUM; i++)
		priv->temp_monitor_en[i] = false;
	shared_priv->temp_central_ports &= ~BIT(port_idx);
	shared_priv->temp_slot_mask &= ~BIT(slot);
	qce1204_hwmon_tsens_apply(phydev, shared_priv);
	mutex_unlock(&shared_priv->temp_lock);
}

/*
 * qce1204_thermal_power_down_locked() - lock-free thermal-shutdown core.
 *
 * genphy_c45_pma_suspend()/_resume() only take the MDIO bus lock
 * (phy_lock_mdio_bus()), not phydev->lock, so it is safe to call them here
 * from qce1204_thermal_check(), which itself runs from read_status() with
 * phydev->lock already held.
 *
 * Limitation: temp_shutdown_latched is a software-only flag and is NOT
 * synchronized with the standard phylib suspend/resume state
 * (phydev->state == PHY_HALTED).  If the system calls phy_suspend() or
 * phy_resume() independently (e.g. via ethtool, system sleep), the latch
 * state may become inconsistent.  This is a known limitation of the
 * best-effort software thermal path.
 */
static void qce1204_thermal_power_down_locked(struct phy_device *phydev)
{
	struct qce1204_priv *priv = phydev->priv;

	if (priv->temp_shutdown_latched)
		return;
	priv->temp_shutdown_latched = true;
	if (genphy_c45_pma_suspend(phydev)) {
		phydev_err(phydev, "thermal: suspend failed, shutdown not latched\n");
		priv->temp_shutdown_latched = false;
	}
}

static void qce1204_thermal_power_up_locked(struct phy_device *phydev)
{
	struct qce1204_priv *priv = phydev->priv;

	if (!priv->temp_shutdown_latched)
		return;
	priv->temp_shutdown_latched = false;
	if (genphy_c45_pma_resume(phydev)) {
		phydev_err(phydev, "thermal: resume failed, shutdown remains latched\n");
		priv->temp_shutdown_latched = true;
	}
}

/*
 * qce1204_thermal_check() - best-effort SW over-temperature poll, called
 * from the tail of qce1204_phy_read_status(). Never fails/propagates an
 * error to its caller.
 *
 * Channels whose tempX_enable is clear are skipped, and the check is abandoned
 * altogether once none is left.  Both the shutdown and the recovery verdict
 * therefore rest only on the channels that were enabled when this round
 * sampled them.
 */
void qce1204_thermal_check(struct phy_device *phydev)
{
	struct qce1204_priv *priv = phydev->priv;
	bool any_crit = false, all_recovered = true;
	unsigned int sampled = 0;
	int i;

	if (!priv)
		return;

	for (i = 0; i < QCE1204_SENSORS_NUM; i++) {
		long temp;

		if (!priv->temp_monitor_en[i])
			continue;
		sampled++;
		temp = qce1204_hwmon_temp_read(phydev, i);

		if (temp >= priv->temp_crit_mdeg[i]) {
			dev_err_ratelimited(&phydev->mdio.dev,
				"thermal: sensor %d critical temp %ld mC >= %ld mC, shutting down\n",
				i, temp, priv->temp_crit_mdeg[i]);
			any_crit = true;
		} else if (temp >= priv->temp_warn_mdeg[i]) {
			dev_warn_ratelimited(&phydev->mdio.dev,
				"thermal: sensor %d warning temp %ld mC >= %ld mC\n",
				i, temp, priv->temp_warn_mdeg[i]);
		}

		/* Recovery is measured from crit, not warn, to avoid hysteresis
		 * asymmetry when warn and crit are far apart.  Strict `>` (not `>=`)
		 * is intentional: a temperature exactly at crit - HYSTERESIS is not
		 * yet considered recovered, matching the inclusive `>=` used for
		 * shutdown and providing a small additional margin against noise.
		 */
		if (temp > (priv->temp_crit_mdeg[i] - QCE1204_THERMAL_HYSTERESIS_MDEG))
			all_recovered = false;
	}

	/*
	 * The verdict rests on the samples actually taken this round, not on
	 * the enabled set observed before the loop: tempX_enable is written
	 * without temp_lock held here, so it can be cleared while the loop
	 * runs.  A round that read no channel at all has nothing to judge by,
	 * and leaves a latched shutdown in place.
	 */
	if (!sampled) {
		if (priv->temp_shutdown_latched)
			dev_warn_ratelimited(&phydev->mdio.dev,
				"thermal: all channels disabled while shutdown is latched; PHY stays powered down\n");
		return;
	}

	if (!priv->temp_shutdown_latched && any_crit) {
		qce1204_thermal_power_down_locked(phydev);
	} else if (priv->temp_shutdown_latched && all_recovered) {
		phydev_warn(phydev, "thermal: all sensors recovered, powering up\n");
		qce1204_thermal_power_up_locked(phydev);
	}
}
