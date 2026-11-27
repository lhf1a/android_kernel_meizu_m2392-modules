// SPDX-License-Identifier: GPL-2.0-only
/*
 * Dongwoon DW9784 OIS firmware check & download support for Meizu 20 INFINITY (m2392).
 */

#include <linux/delay.h>
#include <linux/unaligned.h>
#include "cam_debug_util.h"
#include "cam_ois_dw9784.h"

#define DW9784_CHIP_ID		0x9784
#define DW9784_SEC_CHIP_ID	0x0020
#define DW9784_FW_MIN_SIZE	0x5200
#define DW9784_FW_VER_OFFSET	0x51FA
#define DW9784_FW_DATE_OFFSET	0x51FC
#define DW9784_MAIN_FW_WORDS	0x2800
#define DW9784_PID_FW_OFFSET	0x5000
#define DW9784_PID_FW_WORDS	0x0100

static int dw9784_cci_read(struct camera_io_master *io, u16 addr, u16 *val)
{
	u32 tmp = 0;
	int rc;

	rc = camera_io_dev_read(io, addr, &tmp,
				CAMERA_SENSOR_I2C_TYPE_WORD,
				CAMERA_SENSOR_I2C_TYPE_WORD, false);
	if (!rc && val)
		*val = (u16)tmp;
	return rc;
}

static int dw9784_cci_write(struct camera_io_master *io, u16 addr, u16 val)
{
	struct cam_sensor_i2c_reg_array reg = {
		.reg_addr = addr,
		.reg_data = val,
		.delay = 0,
		.data_mask = 0,
	};
	struct cam_sensor_i2c_reg_setting setting = {
		.reg_setting = &reg,
		.size = 1,
		.addr_type = CAMERA_SENSOR_I2C_TYPE_WORD,
		.data_type = CAMERA_SENSOR_I2C_TYPE_WORD,
		.delay = 0,
	};

	return camera_io_dev_write(io, &setting);
}

static void dw9784_ois_reset(struct camera_io_master *io)
{
	dw9784_cci_write(io, 0xD002, 0x0001);
	usleep_range(4000, 4010);
	dw9784_cci_write(io, 0xD001, 0x0001);
	usleep_range(25000, 25010);
	dw9784_cci_write(io, 0xEBF1, 0x56FA);
}

static void dw9784_flash_access(struct camera_io_master *io)
{
	dw9784_cci_write(io, 0xFAFA, 0x98AC);
	usleep_range(1000, 1010);
	dw9784_cci_write(io, 0xF053, 0x70BD);
	usleep_range(1000, 1010);
}

static void dw9784_code_pt_off(struct camera_io_master *io)
{
	dw9784_cci_write(io, 0xFD00, 0x5252);
	usleep_range(1000, 1010);
}

static int dw9784_whoami_chk(struct camera_io_master *io)
{
	u16 sec_chip_id = 0;
	int rc;

	dw9784_cci_write(io, 0xD000, 0x0001);
	usleep_range(4000, 4010);
	dw9784_cci_write(io, 0xD001, 0x0000);
	usleep_range(1000, 1010);
	dw9784_flash_access(io);

	rc = dw9784_cci_read(io, 0xD060, &sec_chip_id);
	if (rc)
		sec_chip_id = 0;

	if (sec_chip_id != DW9784_SEC_CHIP_ID) {
		CAM_ERR(CAM_OIS, "[dw9784] sec_chip_id check fail: 0x%04X",
			sec_chip_id);
		dw9784_cci_write(io, 0xD000, 0x0000);
		return -ENODEV;
	}
	return 0;
}

static u16 dw9784_chip_id_chk(struct camera_io_master *io)
{
	u16 chip_id = 0;

	if (dw9784_cci_read(io, 0x7000, &chip_id))
		chip_id = 0;
	return chip_id;
}

static int dw9784_checksum_fw_chk(struct camera_io_master *io)
{
	u16 reg_checksum = 0;
	u16 status = 0;

	dw9784_cci_read(io, 0x700C, &reg_checksum);
	if (dw9784_cci_read(io, 0x700D, &status))
		return -EIO;

	if (status & 0x0001) {
		CAM_ERR(CAM_OIS,
			"[dw9784] fw checksum error (csum=0x%04X status=0x%04X)",
			reg_checksum, status);
		return -EINVAL;
	}
	return 0;
}

static void dw9784_fw_eflash_erase(struct camera_io_master *io)
{
	static const u16 sectors[] = { 0x0000, 0x0008, 0x0010, 0x0018, 0x0020 };
	size_t i;

	for (i = 0; i < ARRAY_SIZE(sectors); i++) {
		dw9784_cci_write(io, 0xDE03, sectors[i]);
		usleep_range(1000, 1010);
		dw9784_cci_write(io, 0xDE04, 0x0002);
		usleep_range(10000, 10010);
	}
}

static void dw9784_pid_erase(struct camera_io_master *io)
{
	dw9784_cci_write(io, 0xDE03, 0x0000);
	usleep_range(1000, 1010);
	dw9784_cci_write(io, 0xDE04, 0x0008);
	usleep_range(10000, 10010);
}

static int dw9784_select_fmc(struct camera_io_master *io, u16 target)
{
	u16 val = 0;
	int rc;

	dw9784_cci_write(io, 0xDE01, target);
	usleep_range(1000, 1010);
	rc = dw9784_cci_read(io, 0xDE01, &val);
	if (!rc && val == target)
		return 0;

	CAM_WARN(CAM_OIS, "[dw9784] FMC 1st mismatch: got 0x%04X expected 0x%04X",
		 val, target);
	dw9784_cci_write(io, 0xDE01, target);
	usleep_range(1000, 1010);
	rc = dw9784_cci_read(io, 0xDE01, &val);
	if (!rc && val == target)
		return 0;

	CAM_ERR(CAM_OIS, "[dw9784] FMC 2nd fail: got 0x%04X expected 0x%04X",
		val, target);
	return -EIO;
}

static int dw9784_erase_mtp_rewritefw(struct camera_io_master *io)
{
	dw9784_cci_write(io, 0xD001, 0x0000);
	usleep_range(1000, 1010);
	dw9784_flash_access(io);

	if (dw9784_select_fmc(io, 0x0000))
		return -EIO;

	dw9784_code_pt_off(io);
	dw9784_cci_write(io, 0xDE03, 0x0027);
	usleep_range(1000, 1010);
	dw9784_cci_write(io, 0xDE04, 0x0008);
	usleep_range(10000, 10010);
	dw9784_cci_write(io, 0xD000, 0x0000);
	return 0;
}

int dw9784_check_fw_download(struct camera_io_master *io,
			     const u8 *fw_data, size_t fw_size)
{
	u16 chip_id, ver_cur = 0, date_cur = 0;
	u16 ver_latest, date_latest;
	int need_download = 1;

	if (!io || !fw_data || fw_size < DW9784_FW_MIN_SIZE) {
		CAM_ERR(CAM_OIS, "[dw9784] invalid fw args (size=%zu)", fw_size);
		return -EINVAL;
	}

	dw9784_ois_reset(io);
	if (dw9784_whoami_chk(io))
		return -ENODEV;

	chip_id = dw9784_chip_id_chk(io);
	if (chip_id == DW9784_CHIP_ID && dw9784_checksum_fw_chk(io) == 0)
		need_download = 0;

	ver_latest = get_unaligned_be16(fw_data + DW9784_FW_VER_OFFSET);
	date_latest = get_unaligned_be16(fw_data + DW9784_FW_DATE_OFFSET);

	if (dw9784_cci_read(io, 0x7001, &ver_cur))
		ver_cur = 0;
	if (dw9784_cci_read(io, 0x7002, &date_cur))
		date_cur = 0;

	if (ver_cur != ver_latest || date_cur != date_latest) {
		CAM_INFO(CAM_OIS,
			 "[dw9784] fw mismatch: chip=0x%04X ver=0x%04X/0x%04X date=0x%04X/0x%04X",
			 chip_id, ver_cur, ver_latest, date_cur, date_latest);
		need_download = 1;
	}

	return need_download;
}

int dw9784_download_fw(struct camera_io_master *io,
		       const u8 *fw_data, size_t fw_size)
{
	size_t i;

	if (!io || !fw_data || fw_size < DW9784_FW_MIN_SIZE)
		return -EINVAL;

	dw9784_cci_write(io, 0xD001, 0x0000);
	dw9784_flash_access(io);
	usleep_range(1000, 1010);

	if (dw9784_select_fmc(io, 0x0000))
		return -EIO;

	dw9784_code_pt_off(io);
	dw9784_fw_eflash_erase(io);

	for (i = 0; i < DW9784_MAIN_FW_WORDS; i++) {
		u16 word = get_unaligned_be16(fw_data + i * 2);

		dw9784_cci_write(io, 0x8000 + i, word);
	}

	if (dw9784_select_fmc(io, 0x1000))
		return -EIO;

	dw9784_pid_erase(io);

	for (i = 0; i < DW9784_PID_FW_WORDS; i++) {
		u16 word = get_unaligned_be16(fw_data + DW9784_PID_FW_OFFSET + i * 2);

		dw9784_cci_write(io, 0x8000 + i, word);
	}

	dw9784_ois_reset(io);
	if (dw9784_checksum_fw_chk(io)) {
		CAM_ERR(CAM_OIS, "[dw9784] post-download checksum failed");
		return -EIO;
	}

	CAM_INFO(CAM_OIS, "[dw9784] fw download success");
	return 0;
}

void dw9784_post_firmware_download(struct camera_io_master *io)
{
	dw9784_ois_reset(io);
	if (dw9784_checksum_fw_chk(io)) {
		dw9784_erase_mtp_rewritefw(io);
		dw9784_cci_write(io, 0xD000, 0x0000);
		usleep_range(1000, 1010);
	}
}
