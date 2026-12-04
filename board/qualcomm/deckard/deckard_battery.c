#include <fs.h>
#include <command.h>
#include <linux/delay.h>
#include <led.h>

#include "pm8550b.h"
#include "pmk8550.h"
#include "smb1510.h"
#include <power/max17320_fg.h>
#include <power/northgate_hotswap.h>
#include <sysreset.h>

#include "deckard.h"
#include "deckard_battery.h"
#include "deckard_log.h"

#define BATTERY_MIN_BOOT_VOLTAGE    7200
#define BATTERY_DEAD_VOLTAGE        6000
#define BOULDER_SWITCH_SETTLE_MS    100

static const char * const battery_str[] =
{
	[BATTERY_UNKNOWN]  = "unknown",
	[BATTERY_INTERNAL] = "internal",
	[BATTERY_EXTERNAL] = "external",
};

/**
 * sign_extend32 - sign extend a 32-bit value using specified bit as sign-bit
 * @value: value to sign extend
 * @index: 0 based bit index (0<=index<32) to sign bit
 *
 * This is safe to use for 16- and 8-bit types as well.
 */
static __always_inline __s32 sign_extend32(__u32 value, int index)
{
	__u8 shift = 31 - index;
	return (__s32)(value << shift) >> shift;
}

static void deckard_battery_enable_charging(struct udevice *pm8550b);

#if 0
typedef int (*printf_func_t)(const char *, ...);
typedef void (*udelay_func_t)(unsigned long);
typedef int (*pmic_write_t)(struct udevice *, uint reg, uint value);
typedef int (*pmic_masked_write_t)(struct udevice *, uint reg, uint mask, uint value);
typedef int (*pmic_read_t)(struct udevice *, uint reg);

/// @brief  dead battery recovery pointer table that is shared with dead battery recovery program.
///         Hopefully it is obvious that they must match
typedef struct {
	printf_func_t       printf_func;
	udelay_func_t       udelay_func;
	struct udevice     *pmic_pmk8550;
	struct udevice     *pmic_pm8550b;
	pmic_write_t        spmi_write_func;
	pmic_masked_write_t spmi_masked_write_func;
	pmic_read_t         spmi_read_func;
	pmic_write_t        smb1510_write_func;
	pmic_masked_write_t smb1510_masked_write_func;
	pmic_read_t         smb1510_read_func;

} dbr_pointer_table_t;

static dbr_pointer_table_t s_pointer_table = {
	.printf_func               = printf,
	.udelay_func               = udelay,
	.pmic_pmk8550              = NULL,
	.pmic_pm8550b              = NULL,
	.spmi_write_func           = pmic_reg_write,
	.spmi_masked_write_func    = pmic_clrsetbits,
	.spmi_read_func            = pmic_reg_read,
	.smb1510_write_func        = smb1510_write,
	.smb1510_masked_write_func = smb1510_masked_write,
	.smb1510_read_func         = smb1510_read,
};

static int deckard_battery_load_recovery_program(void)
{
	#define DEVPARTMAXLEN 16
	#define LOADADDRMAXLEN 20

	int  argc = 5;
	char *argv[5];
	char arg0[] = "do_the_dew";
	char arg1[] = "scsi";
	char arg2[DEVPARTMAXLEN];  //e.g. "1:d"
	char arg3[LOADADDRMAXLEN]; //e.g. "0xa7000000"
	char arg4[] = "dead_battery_recovery.bin";

	strncpy(arg2, deckard_get_fw_part(), DEVPARTMAXLEN); //this returns 1:d for example
	snprintf(arg3, LOADADDRMAXLEN, "0x%x", CONFIG_SYS_LOAD_ADDR); //this returns 1:d for example

	argv[0]=arg0;
	argv[1]=arg1;
	argv[2]=arg2;
	argv[3]=arg3;
	argv[4]=arg4;

	deckard_log("loading dead battery program with args: %s, %s, %s, %s, %s\n",argv[0],argv[1],argv[2],argv[3],argv[4]);
	return do_load(NULL, 0, argc, argv, FS_TYPE_EROFS);
}

static int deckard_battery_run_recovery_program(void)
{
	int   argc    = 1;
	char *argv[1] = {(char *)&s_pointer_table};

	return do_go_exec((void *)CONFIG_SYS_LOAD_ADDR, argc, argv);
}
#endif

// Boulder: switch to the highest charged battery if the active battery
//		    is too low too boot (either the DSP or userspace)
static void deckard_select_boot_battery( deckard_devices_t *p_devices )
{
	struct udevice *pm8550b = p_devices->pm8550b;
	struct udevice *p_northgate = p_devices->boulder_northgate;

	if ( !p_northgate || !p_devices->max17320 || !p_devices->max17320_external )
	{
		return;
	}

	battery_t active_battery = northgate_hotswap_get_active_battery( p_northgate );
	battery_t inactive_battery = ( active_battery == BATTERY_INTERNAL ? BATTERY_EXTERNAL : BATTERY_INTERNAL );
	deckard_log( "%s battery is powering system\n", battery_str[active_battery] );

	// If the system can't identify the active battery, do not make any changes
	if ( active_battery == BATTERY_UNKNOWN )
	{
		return;
	}

	// Check if no switch necessary to boot.  Let downstream tasks manage charging and switching profiles
	// Note: both _ok_for_userspace() and _ok_for_dsp() only consider which battery is actively powering
	//	   the system
	if ( deckard_battery_ok_for_userspace( p_devices ) && deckard_battery_ok_for_dsp( p_devices ) )
	{
		return;
	}

	// Active battery is too low to boot. Switch to the inactive battery if it has a higher charge
	struct udevice *p_max17320_active = ( ( active_battery == BATTERY_INTERNAL ) ? p_devices->max17320 : p_devices->max17320_external );
	struct udevice *p_max17320_inactive = ( ( active_battery == BATTERY_EXTERNAL ) ? p_devices->max17320 : p_devices->max17320_external );

	int active_soc = deckard_battery_get_capacity( p_max17320_active );
	int active_ocv = deckard_battery_get_vfocv( p_max17320_active );
	int inactive_soc = deckard_battery_get_capacity( p_max17320_inactive );
	int inactive_ocv = deckard_battery_get_vfocv( p_max17320_inactive );

	// On any error, default to leaving the system alone and do not switch batteries
	if ( active_soc < 0 || active_ocv < 0 || inactive_soc < 0 || inactive_ocv < 0 )
	{
		deckard_log( "Error reading battery levels (active: %i soc %i ocv, inactive: %i soc %i ocv)\n",
					active_soc, active_ocv, inactive_soc, inactive_ocv );
		return;
	}

	// If the active battery reports a higher voltage or SOC than the inactive, do not switch batteries
	if ( ( active_ocv >= inactive_ocv ) || ( active_soc >= inactive_soc ) )
	{
		return;
	}

	deckard_log( "%s battery active, too low to boot (%i soc, %i ocv), switching to %s battery (%i soc, %i ocv)\n",
				 battery_str[active_battery], active_soc, active_ocv,
				 battery_str[inactive_battery], inactive_soc, inactive_ocv );

	// A switch is warranted
	// Charging may already be enabled on entry. Turn it off during the switch
	if ( pm8550b_enable_charging( pm8550b, false ) )
	{
		deckard_log( "Failed to disable charging, not switching battery\n" );
		return;
	}

	northgate_hotswap_select_battery( p_northgate, inactive_battery );
	mdelay( BOULDER_SWITCH_SETTLE_MS );

	active_battery = northgate_hotswap_get_active_battery( p_northgate );
	deckard_log( "Active battery is now %s\n", battery_str[active_battery] );
}

void deckard_battery_prep_for_boot( deckard_devices_t *p_devices )
{
	struct udevice *pmk8550 = p_devices->pmk8550;
	struct udevice *pm8550b = p_devices->pm8550b;
	struct udevice *p_northgate = p_devices->boulder_northgate;

	int ret;
	uint16_t battery_mv;

	if ( p_northgate )
	{
		// Note: Switching batteries disables charging.  Re-enabled below in 'complete'
		deckard_select_boot_battery( p_devices );
	}

	// Get Battery Voltage to Check for UVLO
	// Note: pmk8550_get_battery_voltage returns the voltage level for whichever
	//	   battery is actively powering the system
	ret = pmk8550_get_battery_voltage(pmk8550, &battery_mv);
	if (ret < 0) {
		deckard_log("Failed to read battery voltage\n");
		deckard_log("Attempting to boot anyway!\n");
		goto complete;
	}

	// If on boulder, identify which battery is powering the system
	if (p_northgate)
	{
		battery_t active_battery = northgate_hotswap_get_active_battery( p_northgate );
		deckard_log("Battery: %d mV (source: %s)\n", battery_mv, battery_str[active_battery]);
	}
	else
		deckard_log("Battery: %d mV\n", battery_mv);

#if 0
	soc = deckard_battery_get_capacity(p_devices->max17320);
	if ( soc >= 0 ) {
		deckard_log("Battery: %d %%\n", soc);
		if (soc >= BATTERY_MIN_BOOT_SOC) {
			// OK to boot
			// Enable Charging
			goto complete;
		}
	} else {
		// fall back to voltage if capacity read fails
		if (battery_mv >= BATTERY_MIN_BOOT_VOLTAGE) {
			// OK to boot
			// Enable Charging
			goto complete;
		}
	}

	// Check for UVLO (or charging and (trickle or precharge))
	ret = deckard_battery_load_recovery_program();
	if (ret != 0) {
		deckard_log("Dead Battery Recovery load failed on error: %d\n", ret);
		deckard_log("Attempting to boot anyway!\n");
		goto complete;
	}

	s_pointer_table.pmic_pmk8550 = pmk8550;
	s_pointer_table.pmic_pm8550b = pm8550b;

	ret = deckard_battery_run_recovery_program();
	if (ret != 0) {
		deckard_log("Dead Battery Recovery Exec Failed on Error: %d\n", ret);
		deckard_log("Attempting to boot anyway!\n");
		goto complete;
	}
#endif

complete:
	// Enable Charging
	deckard_battery_enable_charging(pm8550b);
}

static void deckard_battery_enable_charging(struct udevice *pm8550b)
{
	int ret = 0;

	/* Set Fast Charge Current to 1,200 mA (QPH1 path limit - exp. tested) */
	ret |= pm8550b_set_fast_charge_current(pm8550b, 1000);

	/* Set Max Fast Charge Current to 1,200 mA (QPH1 path limit - exp. tested)) */
	ret |= pm8550b_set_max_fast_charge_current(pm8550b, 1000);

	/* Set Float Voltage to 8,900 mV */
	ret |= pm8550b_set_float_voltage(pm8550b, 8900);

	/* Set Max Float Voltage to 8,900 mV */
	ret |= pm8550b_set_max_float_voltage(pm8550b, 8900);

	/* Set Termination Current to 150 mA */
	ret |= pm8550b_set_termination_current(pm8550b, 150);

	/* Ensure Charging Watchdog is Off */
	ret |= pm8550b_enable_watchdog(pm8550b, false);

	/* Enable Charging */
	ret |= pm8550b_enable_charging(pm8550b, true);

	deckard_log("Charger: %s\n", ret == 0 ? "Enabled" : "Setup Failure");

	//pm8550b_test(pm8550b, true);
}

int deckard_spl_battery_enable_charging(struct udevice *pm8550b)
{
	int ret = 0;

	/* Set Fast Charge Current to 1,200 mA (QPH1 path limit - exp. tested) */
	ret |= pm8550b_set_fast_charge_current(pm8550b, 1000);

	/* Set Max Fast Charge Current to 1,200 mA (QPH1 path limit - exp. tested)) */
	ret |= pm8550b_set_max_fast_charge_current(pm8550b, 1000);

	/* Set Float Voltage to 8,900 mV */
	ret |= pm8550b_set_float_voltage(pm8550b, 8900);

	/* Set Max Float Voltage to 8,900 mV */
	ret |= pm8550b_set_max_float_voltage(pm8550b, 8900);

	/* Set Termination Current to 150 mA */
	ret |= pm8550b_set_termination_current(pm8550b, 150);

	/* Ensure Charging Watchdog is Off */
	ret |= pm8550b_enable_watchdog(pm8550b, false);

	/* Enable Charging */
	ret |= pm8550b_enable_charging(pm8550b, true);

	deckard_log("Charger: %s\n", ret == 0 ? "Enabled" : "Setup Failure");

	return ret;
}

bool deckard_battery_is_charging_enabled(struct udevice *pm8550b)
{
	return pm8550b_is_charging_enabled(pm8550b);
}

int deckard_battery_ok_for_userspace( deckard_devices_t *p_devices )
{
	struct udevice *p_max17320 = p_devices->max17320;
	struct udevice *p_northgate = p_devices->boulder_northgate;

	// Boulder: consideration for boot should be against only the battery is actually
	// powering the system. The other inactive battery may be sufficiently charged,
	// but the system may still brown out if the active battery is to low
	if ( p_northgate && ( northgate_hotswap_get_active_battery( p_northgate ) == BATTERY_EXTERNAL ) )
	{
		p_max17320 = p_devices->max17320_external;
	}

	if ( !p_max17320 )
		return true; // error should fail in direction of allow booting

	{
		int soc = deckard_battery_get_capacity( p_max17320 );
		int ocv = deckard_battery_get_vfocv( p_max17320 );
		if ( soc < 0 || ocv < 0 )
			return true; // error should fail in direction of allow booting

		if ( soc >= BATTERY_MIN_BOOT_SOC && ocv > OCV_BOOT_VOLTAGE )
			return true;
	}

	return false;
}

int deckard_battery_ok_for_dsp( deckard_devices_t *p_devices )
{
	struct udevice *p_max17320 = p_devices->max17320;
	struct udevice *p_northgate = p_devices->boulder_northgate;

	// Boulder: consideration for boot should be against only the battery is actually
	// powering the system. The other inactive battery may be sufficiently charged,
	// but the system may still brown out if the active battery is to low
	if ( p_northgate && ( northgate_hotswap_get_active_battery( p_northgate ) == BATTERY_EXTERNAL ) )
	{
		p_max17320 = p_devices->max17320_external;
	}

	if ( !p_max17320 )
		return true; // error should fail in direction of allow booting

	// VF OCV must be above boot voltage to survive charging pause and PD Negotiation.
	// ADSP controls high charging mode. prior to ADSP being initialized, it's still
	// capable of charging in lower (typically 5V@1A) mode.
	{
		int ocv = deckard_battery_get_vfocv( p_max17320 );
		if ( ocv > OCV_BOOT_VOLTAGE || ocv < 0 )
			return true;
	}

	return false;
}

int deckard_spl_battery_charging_setup(uint16_t * battery_voltage)
{
	int             ret;
	struct udevice *pmk8550;
	struct udevice *pm8550b;
	uint16_t		battery_mv;

	// Find the PMK8650
	ret = pmic_get("pmic@0", &pmk8550);
	if (ret != 0) {
		deckard_log("Failed to Find PMK8650\n");
		return ret;
	}

	// Find the PM8550B
	ret = pmic_get("pmic@7", &pm8550b);
	if (ret != 0) {
		deckard_log("Failed to Find PM8550B\n");
		return ret;
	}

	// Find the smb1510
	ret = smb1510_read_revid(pmk8550);
	if (ret != 0) {
		deckard_log("Failed to Find SMB1510\n");
		return ret;
	}

	/* Get Battery Voltage to Check for UVLO */
	ret = pmk8550_get_battery_voltage(pmk8550, &battery_mv);
	if (ret < 0) {
		deckard_log("Failed to read battery voltage\n");
		deckard_log("Attempting to boot anyway!\n");
		*battery_voltage = SPL_BATTERY_MIN_BOOT_VOLTAGE;
		return ret;
	}

	*battery_voltage = battery_mv;
	deckard_log("Battery: %d mV\n", battery_mv);

	// Enable Charging
	deckard_spl_battery_enable_charging(pm8550b);

	return 0;
}

int deckard_battery_get_capacity(struct udevice *max17320)
{
	uint8_t reg[2];
	if ( pmic_read(max17320, REPSOC_REG, reg, 2) ) {
		deckard_log("failed to get battery capacity\n");
		return -EIO;
	}

	// RepSOC LSB: 1/256 %
	// return SOC >> 8;
	const int soc = reg[1];
	// const int soc_frac = (int)reg[0] * 10 / 256;
	// deckard_log("SOC: %02d.%1d\n", soc, soc_frac);

	return soc;
}

int deckard_battery_get_vfocv(struct udevice *max17320)
{
	uint8_t reg[2];
	if ( pmic_read(max17320, VFOCV_REG, reg, 2) ) {
		deckard_log("failed to get battery OCV\n");
		return -EIO;
	}

	// Scale to 2S, 0.078125 mV/lsb
	const int ocv = (int32_t)((((uint32_t)reg[1]) << 8) + reg[0])*2*7813/1000/100;
	// deckard_log("OCV: %d mV\n", ocv);

	return ocv;
}

int deckard_battery_get_avg_vcell(struct udevice *max17320)
{
	uint8_t reg[2];
	if ( pmic_read(max17320, AVGVCELL_REG, reg, 2) ) {
		deckard_log("failed to get battery Average Cell Voltage\n");
		return -EIO;
	}

	// Scale to 2S, 0.078125 mV/lsb
	const int avg_vcell = (int32_t)((((uint32_t)reg[1]) << 8) + reg[0])*2*7813/1000/100;
	// deckard_log("Avg. VCell: %d mV\n", avg_vcell);

	return avg_vcell;
}

int deckard_battery_get_avg_current(struct udevice *max17320)
{
	uint8_t reg[2];
	if ( pmic_read(max17320, AVGCURRENT_REG, reg, 2) ) {
		deckard_log("failed to get battery Average Current\n");
		return -EIO;
	}

	// resolution = 625 uA / lsb
	uint16_t raw_val = (((uint16_t)reg[1]) << 8) + reg[0];
	const int avg_current = sign_extend32(raw_val, 15) * 625 / 1000;
	// deckard_log("Avg. Current: %d mA\n", avg_current);

	return avg_current;
}


int deckard_battery_set_ship_mode(struct udevice *max17320, struct udevice *pm8550b)
{
	uint8_t reg[2];
	int ret = 0;
	int len;

	if(!max17320 || !pm8550b)
		return -EINVAL;

	len = 2;
	if ( pmic_read(max17320, CONFIG_REG, reg, len) ) {
		deckard_log("failed to get fg ship mode\n");
		return -EIO;
	}

	if ( pm8550b_pause_charging(pm8550b, true) ) {
		deckard_log("failed to pause charging\n");
		return -EIO;
	}

	reg[0] |= MAX17330_CONFIG_SHIP;
	if ( pmic_write(max17320, CONFIG_REG, reg, len) ) {
		deckard_log("failed to set fg ship mode\n");
		ret = -EIO;
		goto cleanup;
	}

	if ( pm8550b_set_ship_mode(pm8550b, true) ) {
		deckard_log("failed to set pm8550b ship mode\n");
		goto cleanup;
	}

	return 0;

cleanup:
	//unpause charging
	pm8550b_pause_charging(pm8550b, false);
	//take max17320 out of ship mode
	reg[0] &= ~MAX17330_CONFIG_SHIP;
	pmic_write(max17320, CONFIG_REG, reg, 2);
	return ret;
}