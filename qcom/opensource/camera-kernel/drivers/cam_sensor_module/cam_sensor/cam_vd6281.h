/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_VD6281_H_
#define _CAM_VD6281_H_

#include <linux/platform_device.h>

extern struct platform_driver vd6281_adapter_cci_driver;

int vd6281_module_init(void);
void vd6281_module_exit(void);

#endif /* _CAM_VD6281_H_ */
