/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Dongwoon DW9784 OIS firmware check & download support for Meizu 20 INFINITY (m2392).
 */
#ifndef _CAM_OIS_DW9784_H_
#define _CAM_OIS_DW9784_H_

#include <linux/types.h>
#include "cam_sensor_io.h"

int dw9784_check_fw_download(struct camera_io_master *io_master_info,
			     const u8 *fw_data, size_t fw_size);
int dw9784_download_fw(struct camera_io_master *io_master_info,
		       const u8 *fw_data, size_t fw_size);
void dw9784_post_firmware_download(struct camera_io_master *io_master_info);

#endif /* _CAM_OIS_DW9784_H_ */
