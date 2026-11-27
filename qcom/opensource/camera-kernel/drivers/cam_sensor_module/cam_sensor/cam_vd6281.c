// SPDX-License-Identifier: GPL-2.0-only
/*
 * STMicroelectronics VD6281 multi-spectral ALS / flicker sensor driver
 * for Meizu 20 INFINITY (m2392) Camera Subsystem (CCI + SPI).
 */

#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/component.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include "cam_cci_dev.h"
#include "cam_sensor_io.h"
#include "cam_soc_util.h"
#include "cam_vd6281.h"

/* CCI register access ioctls (/dev/vd6281) */
#define VD6281_IOCTL_WRITE_REG8		_IOW('r', 1, uint16_t)
#define VD6281_IOCTL_READ_REG8		_IOWR('r', 2, uint16_t)
#define VD6281_IOCTL_CONTROL_STATE	_IOWR('r', 3, uint32_t)

/* SPI PDM flicker stream ioctls (/dev/vd6281_spi) */
struct vd6281_spi_info {
	uint32_t chunk_size;
	uint32_t spi_max_frequency;
};

struct vd6281_spi_params {
	uint32_t speed_hz;
	uint16_t nb_samples_per_chunk;
	uint16_t sample_width_bytes;
};

#define VD6281_SPI_IOCTL_GET_INFO	_IOWR('r', 1, struct vd6281_spi_info)
#define VD6281_SPI_IOCTL_SET_PARAMS	_IOW('r', 2, struct vd6281_spi_params)
#define VD6281_SPI_IOCTL_GRAB		_IOWR('r', 3, uint16_t)

struct vd6281_adapter_ctrl {
	struct platform_device *pdev;
	struct cam_hw_soc_info soc_info;
	struct camera_io_master io_master_info;
	struct miscdevice miscdev;
	unsigned int open_cnt;
	bool cci_active;
	bool misc_registered;
	bool sysfs_registered;
};

struct vd6281_spi_data {
	struct spi_device *spi;
	struct miscdevice misc;
	struct mutex lock;
	uint8_t *rx_buf;
	uint16_t *samples_buf;
	uint32_t spi_max_freq;
	uint32_t chunk_size;
	uint32_t speed_hz;
	uint16_t nb_samples_per_chunk;
	uint16_t sample_width_bytes;
};

static DEFINE_MUTEX(cam_vd628x_mutex);
static uint32_t vd6281_cached_device_id;

/* ---------- /dev/vd6281 (CCI adapter) ---------- */

static ssize_t vd6281_deviceid_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	if (vd6281_cached_device_id == 0x70)
		return sysfs_emit(buf, "0x%x\n", 0x70);
	return sysfs_emit(buf, "%d\n", -1);
}

static ssize_t vd6281_deviceid_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	return count;
}

static DEVICE_ATTR_RW(vd6281_deviceid);

static struct attribute *vd6281_debug_sysfs_attrs[] = {
	&dev_attr_vd6281_deviceid.attr,
	NULL,
};

static const struct attribute_group vd6281_debug_sysfs_attr_grp = {
	.attrs = vd6281_debug_sysfs_attrs,
};

static int vd6281_open(struct inode *inode, struct file *file)
{
	struct vd6281_adapter_ctrl *ctrl;
	int rc = 0;

	if (!file || !file->private_data)
		return -EINVAL;

	ctrl = container_of(file->private_data,
			    struct vd6281_adapter_ctrl, miscdev);

	mutex_lock(&cam_vd628x_mutex);
	if (ctrl->open_cnt == 0 && !ctrl->cci_active) {
		rc = camera_io_init(&ctrl->io_master_info);
		if (rc == 0)
			ctrl->cci_active = true;
		else
			pr_err("vd6281: camera_io_init on open failed: %d\n", rc);
	}
	if (rc == 0)
		ctrl->open_cnt++;
	mutex_unlock(&cam_vd628x_mutex);

	return rc;
}

static int vd6281_release(struct inode *inode, struct file *file)
{
	struct vd6281_adapter_ctrl *ctrl;

	if (!file || !file->private_data)
		return -EINVAL;

	ctrl = container_of(file->private_data,
			    struct vd6281_adapter_ctrl, miscdev);

	mutex_lock(&cam_vd628x_mutex);
	if (ctrl->open_cnt > 0)
		ctrl->open_cnt--;
	if (ctrl->open_cnt == 0 && ctrl->cci_active) {
		camera_io_release(&ctrl->io_master_info);
		ctrl->cci_active = false;
	}
	mutex_unlock(&cam_vd628x_mutex);

	return 0;
}

static long vd6281_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct vd6281_adapter_ctrl *ctrl;
	uint8_t reg_buf[2];
	uint32_t val32 = 0;
	int32_t rc = 0;

	BUILD_BUG_ON(VD6281_IOCTL_WRITE_REG8 != 0x40027201U);
	BUILD_BUG_ON(VD6281_IOCTL_READ_REG8 != 0xc0027202U);
	BUILD_BUG_ON(VD6281_IOCTL_CONTROL_STATE != 0xc0047203U);

	if (!file || !file->private_data)
		return -EINVAL;

	ctrl = container_of(file->private_data,
			    struct vd6281_adapter_ctrl, miscdev);

	switch (cmd) {
	case VD6281_IOCTL_WRITE_REG8: {
		struct cam_sensor_i2c_reg_array reg = {};
		struct cam_sensor_i2c_reg_setting ws = {};

		if (copy_from_user(reg_buf, (void __user *)arg, sizeof(reg_buf)))
			return -EFAULT;

		reg.reg_addr = reg_buf[0];
		reg.reg_data = reg_buf[1];
		reg.delay = 0;
		reg.data_mask = 0;

		ws.reg_setting = &reg;
		ws.size = 1;
		ws.addr_type = CAMERA_SENSOR_I2C_TYPE_BYTE;
		ws.data_type = CAMERA_SENSOR_I2C_TYPE_BYTE;
		ws.delay = 0;

		mutex_lock(&cam_vd628x_mutex);
		rc = camera_io_dev_write(&ctrl->io_master_info, &ws);
		mutex_unlock(&cam_vd628x_mutex);
		if (rc < 0) {
			pr_err_ratelimited("vd6281: write reg 0x%02x failed: %d\n",
					   reg_buf[0], rc);
			return rc;
		}
		return 0;
	}
	case VD6281_IOCTL_READ_REG8:
		if (copy_from_user(reg_buf, (void __user *)arg, sizeof(reg_buf)))
			return -EFAULT;

		mutex_lock(&cam_vd628x_mutex);
		rc = camera_io_dev_read(&ctrl->io_master_info, reg_buf[0], &val32,
					CAMERA_SENSOR_I2C_TYPE_BYTE,
					CAMERA_SENSOR_I2C_TYPE_BYTE, false);
		mutex_unlock(&cam_vd628x_mutex);
		if (rc < 0)
			return rc;

		if (reg_buf[0] == 0x00)
			vd6281_cached_device_id = val32 & 0xff;
		reg_buf[1] = (uint8_t)val32;
		if (copy_to_user((void __user *)arg, reg_buf, sizeof(reg_buf)))
			return -EFAULT;
		return 0;

	case VD6281_IOCTL_CONTROL_STATE:
		if (copy_from_user(&val32, (void __user *)arg, sizeof(val32)))
			return -EFAULT;
		pr_debug("vd6281: control state %u\n", val32);
		return 0;

	default:
		return -EINVAL;
	}
}

static const struct file_operations vd6281_fops = {
	.owner = THIS_MODULE,
	.open = vd6281_open,
	.release = vd6281_release,
	.unlocked_ioctl = vd6281_ioctl,
	.compat_ioctl = vd6281_ioctl,
};

static int cam_vd6281_component_bind(struct device *dev,
				     struct device *master_dev, void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct vd6281_adapter_ctrl *ctrl;
	struct cam_sensor_cci_client *cci_client;
	uint32_t cci_master = 0;
	uint32_t sid = 0;
	uint32_t cci_dev_idx = CCI_DEVICE_0;
	uint32_t rev_id = 0;
	int rc;

	ctrl = devm_kzalloc(dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	cci_client = devm_kzalloc(dev, sizeof(*cci_client), GFP_KERNEL);
	if (!cci_client)
		return -ENOMEM;

	ctrl->pdev = pdev;
	ctrl->soc_info.pdev = pdev;
	ctrl->soc_info.dev = dev;
	ctrl->soc_info.dev_name = pdev->name;

	if (dev->parent && dev->parent->of_node)
		of_property_read_u32(dev->parent->of_node, "cell-index",
				     &cci_dev_idx);

	rc = of_property_read_u32(dev->of_node, "cci-master", &cci_master);
	if (rc < 0) {
		pr_err("vd6281: failed to read cci-master: %d\n", rc);
		return rc;
	}

	rc = of_property_read_u32(dev->of_node, "sid", &sid);
	if (rc < 0) {
		pr_err("vd6281: failed to read sid: %d\n", rc);
		return rc;
	}

	ctrl->io_master_info.master_type = CCI_MASTER;
	ctrl->io_master_info.cci_client = cci_client;
	cci_client->i2c_freq_mode = I2C_FAST_PLUS_MODE;
	cci_client->retries = 2;
	cci_client->id_map = 0;
	cci_client->cci_device = (uint16_t)cci_dev_idx;
	cci_client->cci_i2c_master = (enum cci_i2c_master_t)cci_master;
	cci_client->sid = (uint16_t)sid;

	platform_set_drvdata(pdev, ctrl);

	rc = camera_io_init(&ctrl->io_master_info);
	if (rc == 0) {
		int rc_id, rc_rev;

		vd6281_cached_device_id = 0;
		rc_id = camera_io_dev_read(&ctrl->io_master_info, 0x00,
					   &vd6281_cached_device_id,
					   CAMERA_SENSOR_I2C_TYPE_BYTE,
					   CAMERA_SENSOR_I2C_TYPE_BYTE, true);
		rc_rev = camera_io_dev_read(&ctrl->io_master_info, 0x01,
					    &rev_id,
					    CAMERA_SENSOR_I2C_TYPE_BYTE,
					    CAMERA_SENSOR_I2C_TYPE_BYTE, true);
		pr_info("vd6281: probed cci%u master %u sid 0x%02x dev_id=0x%02x(%d) rev=0x%02x(%d)\n",
			cci_dev_idx, cci_master, sid,
			vd6281_cached_device_id, rc_id, rev_id, rc_rev);
		camera_io_release(&ctrl->io_master_info);
	} else {
		pr_warn("vd6281: boot probe camera_io_init rc=%d\n", rc);
	}

	ctrl->miscdev.minor = MISC_DYNAMIC_MINOR;
	ctrl->miscdev.name = "vd6281";
	ctrl->miscdev.fops = &vd6281_fops;
	ctrl->miscdev.mode = 0666;

	rc = misc_register(&ctrl->miscdev);
	if (rc < 0) {
		pr_err("vd6281: misc_register failed: %d\n", rc);
		return rc;
	}
	ctrl->misc_registered = true;

	if (sysfs_create_group(&dev->kobj, &vd6281_debug_sysfs_attr_grp) == 0)
		ctrl->sysfs_registered = true;

	return 0;
}

static void cam_vd6281_component_unbind(struct device *dev,
					struct device *master_dev, void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct vd6281_adapter_ctrl *ctrl = platform_get_drvdata(pdev);

	if (!ctrl)
		return;

	if (ctrl->sysfs_registered) {
		sysfs_remove_group(&dev->kobj, &vd6281_debug_sysfs_attr_grp);
		ctrl->sysfs_registered = false;
	}
	if (ctrl->misc_registered) {
		misc_deregister(&ctrl->miscdev);
		ctrl->misc_registered = false;
	}
	mutex_lock(&cam_vd628x_mutex);
	if (ctrl->cci_active) {
		camera_io_release(&ctrl->io_master_info);
		ctrl->cci_active = false;
	}
	ctrl->open_cnt = 0;
	mutex_unlock(&cam_vd628x_mutex);
}

static const struct component_ops cam_vd6281_component_ops = {
	.bind = cam_vd6281_component_bind,
	.unbind = cam_vd6281_component_unbind,
};

static int vd6281_adapter_cci_probe(struct platform_device *pdev)
{
	return component_add(&pdev->dev, &cam_vd6281_component_ops);
}

static void vd6281_adapter_cci_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &cam_vd6281_component_ops);
}

static const struct of_device_id vd6281_adapter_dt_ids[] = {
	{ .compatible = "st,vd6281_adapter" },
	{ }
};
MODULE_DEVICE_TABLE(of, vd6281_adapter_dt_ids);

struct platform_driver vd6281_adapter_cci_driver = {
	.probe = vd6281_adapter_cci_probe,
	.remove = vd6281_adapter_cci_remove,
	.driver = {
		.name = "vd6281_adapter",
		.owner = THIS_MODULE,
		.of_match_table = vd6281_adapter_dt_ids,
	},
};

/* ---------- /dev/vd6281_spi (PDM flicker bitstream) ---------- */

static int vd6281_spi_open(struct inode *inode, struct file *file)
{
	struct vd6281_spi_data *pdata;
	int rc = 0;

	if (!file || !file->private_data)
		return -EINVAL;

	pdata = container_of(file->private_data, struct vd6281_spi_data, misc);

	mutex_lock(&pdata->lock);
	if (!pdata->rx_buf && pdata->chunk_size > 0) {
		pdata->rx_buf = kmalloc(pdata->chunk_size, GFP_KERNEL);
		if (!pdata->rx_buf)
			rc = -ENOMEM;
	}
	mutex_unlock(&pdata->lock);

	return rc;
}

static int vd6281_spi_release(struct inode *inode, struct file *file)
{
	struct vd6281_spi_data *pdata;

	if (!file || !file->private_data)
		return -EINVAL;

	pdata = container_of(file->private_data, struct vd6281_spi_data, misc);

	mutex_lock(&pdata->lock);
	kfree(pdata->rx_buf);
	pdata->rx_buf = NULL;
	kfree(pdata->samples_buf);
	pdata->samples_buf = NULL;
	mutex_unlock(&pdata->lock);

	return 0;
}

static ssize_t vd6281_spi_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct vd6281_spi_data *pdata;
	struct spi_transfer xfer = {};
	struct spi_message msg;
	ssize_t ret;
	int rc;

	if (!file || !file->private_data)
		return -EINVAL;

	pdata = container_of(file->private_data, struct vd6281_spi_data, misc);

	mutex_lock(&pdata->lock);
	if (!pdata->rx_buf || count > pdata->chunk_size) {
		ret = -EMSGSIZE;
		goto out;
	}

	xfer.rx_buf = pdata->rx_buf;
	xfer.len = count;
	xfer.speed_hz = pdata->speed_hz;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);

	rc = spi_sync(pdata->spi, &msg);
	if (rc < 0) {
		ret = rc;
		goto out;
	}

	if (msg.actual_length > count) {
		ret = -EFAULT;
		goto out;
	}

	if (copy_to_user(buf, pdata->rx_buf, msg.actual_length)) {
		ret = -EFAULT;
		goto out;
	}
	ret = msg.actual_length;

out:
	mutex_unlock(&pdata->lock);
	return ret;
}

static long vd6281_spi_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct vd6281_spi_data *pdata;
	long ret = 0;

	BUILD_BUG_ON(VD6281_SPI_IOCTL_GET_INFO != 0xc0087201U);
	BUILD_BUG_ON(VD6281_SPI_IOCTL_SET_PARAMS != 0x40087202U);
	BUILD_BUG_ON(VD6281_SPI_IOCTL_GRAB != 0xc0027203U);

	if (!file || !file->private_data)
		return -EINVAL;

	pdata = container_of(file->private_data, struct vd6281_spi_data, misc);

	mutex_lock(&pdata->lock);
	switch (cmd) {
	case VD6281_SPI_IOCTL_GET_INFO: {
		struct vd6281_spi_info info = {
			.chunk_size = pdata->chunk_size,
			.spi_max_frequency = pdata->spi_max_freq,
		};

		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			ret = -EFAULT;
		break;
	}
	case VD6281_SPI_IOCTL_SET_PARAMS: {
		struct vd6281_spi_params params;

		if (copy_from_user(&params, (void __user *)arg, sizeof(params))) {
			ret = -EFAULT;
			break;
		}
		if (!params.speed_hz || !params.nb_samples_per_chunk ||
		    !params.sample_width_bytes ||
		    (size_t)params.nb_samples_per_chunk *
			    params.sample_width_bytes > pdata->chunk_size) {
			ret = -EINVAL;
			break;
		}

		kfree(pdata->samples_buf);
		pdata->samples_buf = kcalloc(params.nb_samples_per_chunk,
					     sizeof(uint16_t), GFP_KERNEL);
		if (!pdata->samples_buf) {
			ret = -ENOMEM;
			break;
		}

		pdata->speed_hz = params.speed_hz;
		pdata->nb_samples_per_chunk = params.nb_samples_per_chunk;
		pdata->sample_width_bytes = params.sample_width_bytes;
		break;
	}
	case VD6281_SPI_IOCTL_GRAB: {
		struct spi_transfer xfer = {};
		struct spi_message msg;
		uint16_t i;
		size_t out_bytes;
		int rc;

		if (!pdata->rx_buf && pdata->chunk_size > 0) {
			pdata->rx_buf = kmalloc(pdata->chunk_size, GFP_KERNEL);
			if (!pdata->rx_buf) {
				ret = -ENOMEM;
				break;
			}
		}
		if (!pdata->rx_buf || !pdata->samples_buf ||
		    !pdata->nb_samples_per_chunk || !pdata->sample_width_bytes) {
			ret = -EINVAL;
			break;
		}

		xfer.rx_buf = pdata->rx_buf;
		xfer.len = pdata->chunk_size;
		xfer.speed_hz = pdata->speed_hz;

		spi_message_init(&msg);
		spi_message_add_tail(&xfer, &msg);

		rc = spi_sync(pdata->spi, &msg);
		if (rc < 0) {
			ret = rc;
			break;
		}
		if (msg.actual_length != pdata->chunk_size) {
			ret = -EFAULT;
			break;
		}

		for (i = 0; i < pdata->nb_samples_per_chunk; i++) {
			const uint8_t *win = pdata->rx_buf +
				(size_t)i * pdata->sample_width_bytes;
			uint16_t acc = 0;
			uint16_t j = 0;

			for (; j + 4 <= pdata->sample_width_bytes; j += 4) {
				uint32_t w;

				memcpy(&w, win + j, sizeof(w));
				acc += (uint16_t)hweight32(w);
			}
			for (; j < pdata->sample_width_bytes; j++)
				acc += (uint16_t)hweight8(win[j]);

			pdata->samples_buf[i] = acc;
		}

		out_bytes = (size_t)pdata->nb_samples_per_chunk * sizeof(uint16_t);
		if (copy_to_user((void __user *)arg, pdata->samples_buf, out_bytes))
			ret = -EFAULT;
		break;
	}
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&pdata->lock);

	return ret;
}

static const struct file_operations vd6281_spi_fops = {
	.owner = THIS_MODULE,
	.open = vd6281_spi_open,
	.release = vd6281_spi_release,
	.read = vd6281_spi_read,
	.unlocked_ioctl = vd6281_spi_ioctl,
	.compat_ioctl = vd6281_spi_ioctl,
};

static int vd6281_spi_driver_probe(struct spi_device *spi)
{
	struct vd6281_spi_data *pdata;
	int rc;

	pdata = devm_kzalloc(&spi->dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	pdata->spi = spi;
	mutex_init(&pdata->lock);
	spi_set_drvdata(spi, pdata);

	if (of_property_read_u32(spi->dev.of_node, "spi-max-frequency",
				 &pdata->spi_max_freq) == 0)
		pdata->speed_hz = pdata->spi_max_freq;
	else
		pdata->speed_hz = spi->max_speed_hz;

	if (of_property_read_u32(spi->dev.of_node, "chunk-size",
				 &pdata->chunk_size) < 0 || !pdata->chunk_size)
		pdata->chunk_size = 0x4000;

	pdata->misc.minor = MISC_DYNAMIC_MINOR;
	pdata->misc.name = "vd6281_spi";
	pdata->misc.fops = &vd6281_spi_fops;
	pdata->misc.mode = 0666;

	rc = misc_register(&pdata->misc);
	if (rc < 0) {
		pr_err("vd6281_spi: misc_register failed: %d\n", rc);
		return rc;
	}

	pr_info("vd6281_spi: registered max_freq=%u chunk_size=%u\n",
		pdata->spi_max_freq, pdata->chunk_size);
	return 0;
}

static void vd6281_spi_driver_remove(struct spi_device *spi)
{
	struct vd6281_spi_data *pdata = spi_get_drvdata(spi);

	if (pdata)
		misc_deregister(&pdata->misc);
}

static const struct of_device_id vd6281_spi_dt_ids[] = {
	{ .compatible = "st,vd6281_spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, vd6281_spi_dt_ids);

static struct spi_driver vd6281_spi_driver = {
	.probe = vd6281_spi_driver_probe,
	.remove = vd6281_spi_driver_remove,
	.driver = {
		.name = "vd6281_spi",
		.owner = THIS_MODULE,
		.of_match_table = vd6281_spi_dt_ids,
	},
};

int vd6281_module_init(void)
{
	int rc;

	rc = platform_driver_register(&vd6281_adapter_cci_driver);
	if (rc < 0) {
		pr_err("vd6281: platform_driver_register failed: %d\n", rc);
		return rc;
	}

	rc = spi_register_driver(&vd6281_spi_driver);
	if (rc < 0) {
		pr_err("vd6281: spi_register_driver failed: %d\n", rc);
		platform_driver_unregister(&vd6281_adapter_cci_driver);
		return rc;
	}

	return 0;
}

void vd6281_module_exit(void)
{
	spi_unregister_driver(&vd6281_spi_driver);
	platform_driver_unregister(&vd6281_adapter_cci_driver);
}
