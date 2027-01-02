// SPDX-License-Identifier: GPL-2.0-only
/*
 * UCSI I2C transport driver for ITE885x USB-C controllers
 *
 * ITE8853/ITE8800-ITE8805 are UCSI-compliant USB-C controllers found on
 * desktop motherboards. They communicate over I2C using UCSI registers at
 * ITE-specific offsets and signal events through a vendor interrupt register.
 */

#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/acpi.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>

#include "ucsi.h"

#define ITE_REG_CCI		0x84
#define ITE_REG_MESSAGE_IN	0x88
#define ITE_REG_CONTROL		0x98
#define ITE_REG_INT_ACK		0xbc
#define ITE_REG_FW_VERSION	0xb6
#define ITE_REG_INT_STATUS	0xbd

#define ITE_INT_VENDOR_ALERT	BIT(0)
#define ITE_INT_CCI		BIT(1)
#define ITE_INT_MASK		(ITE_INT_VENDOR_ALERT | ITE_INT_CCI)

#define ITE_MESSAGE_IN_MAX_LEN	0x10

/* Consecutive failed event reads before the IRQ is given up */
#define ITE_IRQ_FAIL_LIMIT	20
/* ...and how long it then stays off before it is tried again */
#define ITE_IRQ_REARM_MS	60000

enum ucsi_ite_event {
	ITE_EVENT_NONE,
	ITE_EVENT_CCI,
	ITE_EVENT_VENDOR,
};

struct ucsi_ite {
	struct i2c_client *client;
	struct ucsi *ucsi;
	struct mutex event_lock;	/* Serializes IRQ and polling */
	struct mutex received_lock;	/* Protects CCI and message_in */
	u8 message_in[ITE_MESSAGE_IN_MAX_LEN];
	u32 cci;
	u8 fw_version[2];	/* major, minor; zero if the read failed */
	struct dentry *dbg;
	struct mutex dbg_lock;		/* Protects the dbg_* fields */
	u64 dbg_cmd;
	int dbg_ret;
	u8 dbg_data[ITE_MESSAGE_IN_MAX_LEN];
	bool registered;
	/* Failed event reads in a row; IRQ thread, or the re-arm with it off */
	unsigned int irq_fails;
	struct delayed_work irq_rearm_work;
};

static int ucsi_ite_read(struct ucsi_ite *ite, u8 reg, void *val, size_t len)
{
	struct i2c_client *client = ite->client;
	struct i2c_msg msgs[] = {
		{
			.addr = client->addr,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = val,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret == ARRAY_SIZE(msgs))
		return 0;

	ret = ret < 0 ? ret : -EIO;
	dev_err_ratelimited(&client->dev,
			    "register 0x%02x read failed: %d\n", reg, ret);
	return ret;
}

static int ucsi_ite_write(struct ucsi_ite *ite, u8 reg, const void *val,
			  size_t len)
{
	struct i2c_client *client = ite->client;
	u8 buf[sizeof(u64) + 1];
	struct i2c_msg msg = {
		.addr = client->addr,
		.len = len + 1,
		.buf = buf,
	};
	int ret;

	if (len > sizeof(buf) - 1)
		return -EINVAL;

	buf[0] = reg;
	memcpy(&buf[1], val, len);

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret == 1)
		return 0;

	ret = ret < 0 ? ret : -EIO;
	dev_err_ratelimited(&client->dev,
			    "register 0x%02x write failed: %d\n", reg, ret);
	return ret;
}

static int ucsi_ite_process_event(struct ucsi_ite *ite, u32 *cci)
{
	u8 message_in[ITE_MESSAGE_IN_MAX_LEN] = {};
	__le32 raw_cci;
	u8 status;
	u8 len = 0;
	int event;
	int err = 0;
	int ret;

	mutex_lock(&ite->event_lock);

	ret = ucsi_ite_read(ite, ITE_REG_INT_STATUS, &status, sizeof(status));
	if (ret)
		goto out_unlock;

	status &= ITE_INT_MASK;
	if (!status) {
		mutex_lock(&ite->received_lock);
		*cci = ite->cci;
		mutex_unlock(&ite->received_lock);
		ret = ITE_EVENT_NONE;
		goto out_unlock;
	}

	if (status & ITE_INT_CCI) {
		err = ucsi_ite_read(ite, ITE_REG_CCI, &raw_cci,
				    sizeof(raw_cci));
		if (!err) {
			*cci = le32_to_cpu(raw_cci);
			len = UCSI_CCI_LENGTH(*cci);

			if (len > sizeof(message_in)) {
				len = sizeof(message_in);
				*cci &= ~GENMASK(15, 8);
				*cci |= UCSI_SET_CCI_LENGTH(len);
			}
			if (len) {
				err = ucsi_ite_read(ite, ITE_REG_MESSAGE_IN,
						    message_in, len);
			}
		}
	}

	/* Acknowledge each latched event with the value expected by the PPM. */
	if (status & ITE_INT_VENDOR_ALERT) {
		u8 ack = ITE_INT_VENDOR_ALERT;

		ret = ucsi_ite_write(ite, ITE_REG_INT_ACK, &ack, sizeof(ack));
		if (ret)
			goto out_unlock;
	}

	if ((status & ITE_INT_CCI) && !err) {
		u8 ack = ITE_INT_CCI;

		ret = ucsi_ite_write(ite, ITE_REG_INT_ACK, &ack, sizeof(ack));
		if (ret)
			goto out_unlock;
	}

	if (err) {
		ret = err;
		goto out_unlock;
	}

	if (status & ITE_INT_CCI) {
		mutex_lock(&ite->received_lock);
		ite->cci = *cci;
		memset(ite->message_in, 0, sizeof(ite->message_in));
		memcpy(ite->message_in, message_in, len);
		mutex_unlock(&ite->received_lock);
		event = ITE_EVENT_CCI;
	} else {
		mutex_lock(&ite->received_lock);
		*cci = ite->cci;
		mutex_unlock(&ite->received_lock);
		event = ITE_EVENT_VENDOR;
	}

	ret = event;

out_unlock:
	mutex_unlock(&ite->event_lock);
	return ret;
}

static int ucsi_ite_read_version(struct ucsi *ucsi, u16 *version)
{
	/* The ITE interface does not expose a VERSION register. */
	*version = UCSI_VERSION_1_0;
	return 0;
}

static int ucsi_ite_read_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_ite *ite = ucsi_get_drvdata(ucsi);

	mutex_lock(&ite->received_lock);
	*cci = ite->cci;
	mutex_unlock(&ite->received_lock);

	return 0;
}

static int ucsi_ite_poll_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_ite *ite = ucsi_get_drvdata(ucsi);
	int ret;

	ret = ucsi_ite_process_event(ite, cci);
	return ret < 0 ? ret : 0;
}

static int ucsi_ite_read_message_in(struct ucsi *ucsi, void *val, size_t len)
{
	struct ucsi_ite *ite = ucsi_get_drvdata(ucsi);

	size_t n = min(len, sizeof(ite->message_in));

	/*
	 * The chip returns at most 16 bytes. Some callers (the UCSI debugfs
	 * "command" file) pass a larger buffer; fill what exists and zero
	 * the rest instead of failing the command.
	 */
	mutex_lock(&ite->received_lock);
	memcpy(val, ite->message_in, n);
	mutex_unlock(&ite->received_lock);
	if (len > n)
		memset(val + n, 0, len - n);

	return 0;
}

static int ucsi_ite_async_control(struct ucsi *ucsi, u64 command)
{
	struct ucsi_ite *ite = ucsi_get_drvdata(ucsi);
	__le64 raw_command = cpu_to_le64(command);
	int ret;

	if (UCSI_COMMAND(command) == UCSI_PPM_RESET) {
		/* The PPM handles reset internally; do not write it over I2C. */
		mutex_lock(&ite->event_lock);
		mutex_lock(&ite->received_lock);
		ite->cci = UCSI_CCI_RESET_COMPLETE;
		memset(ite->message_in, 0, sizeof(ite->message_in));
		mutex_unlock(&ite->received_lock);
		mutex_unlock(&ite->event_lock);
		return 0;
	}

	mutex_lock(&ite->event_lock);
	mutex_lock(&ite->received_lock);
	ite->cci = 0;
	memset(ite->message_in, 0, sizeof(ite->message_in));
	mutex_unlock(&ite->received_lock);
	ret = ucsi_ite_write(ite, ITE_REG_CONTROL, &raw_command,
			     sizeof(raw_command));
	mutex_unlock(&ite->event_lock);

	return ret;
}

static const struct ucsi_operations ucsi_ite_ops = {
	.read_version = ucsi_ite_read_version,
	.read_cci = ucsi_ite_read_cci,
	.poll_cci = ucsi_ite_poll_cci,
	.read_message_in = ucsi_ite_read_message_in,
	.sync_control = ucsi_sync_control_common,
	.async_control = ucsi_ite_async_control,
};

static irqreturn_t ucsi_ite_irq(int irq, void *data)
{
	struct ucsi_ite *ite = data;
	u32 cci;
	int ret;

	ret = ucsi_ite_process_event(ite, &cci);
	if (ret < 0) {
		/*
		 * The event is still latched and the line still asserted, so
		 * the interrupt fires again at once. Do not spin on a
		 * controller that stopped answering.
		 */
		if (++ite->irq_fails == ITE_IRQ_FAIL_LIMIT) {
			dev_warn(&ite->client->dev,
				 "controller not answering, disabling the interrupt for %u s; connector changes will not be reported\n",
				 ITE_IRQ_REARM_MS / 1000);
			disable_irq_nosync(irq);
			schedule_delayed_work(&ite->irq_rearm_work,
					      msecs_to_jiffies(ITE_IRQ_REARM_MS));
		}
		return IRQ_HANDLED;
	}

	ite->irq_fails = 0;
	if (ret == ITE_EVENT_NONE)
		return IRQ_NONE;

	if (ret == ITE_EVENT_CCI)
		ucsi_notify_common(ite->ucsi, cci);

	return IRQ_HANDLED;
}

/* A still latched event raises the interrupt again as soon as it is on */
static void ucsi_ite_irq_rearm(struct work_struct *work)
{
	struct ucsi_ite *ite = container_of(to_delayed_work(work),
					    struct ucsi_ite, irq_rearm_work);

	dev_info(&ite->client->dev, "re-enabling the interrupt\n");
	ite->irq_fails = 0;
	enable_irq(ite->client->irq);
}

/* Runs before the IRQ is freed; the handler can no longer queue the re-arm */
static void ucsi_ite_stop_rearm(void *data)
{
	struct ucsi_ite *ite = data;

	disable_delayed_work_sync(&ite->irq_rearm_work);
}

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct ucsi_ite *ite = dev_get_drvdata(dev);

	if (!ite->fw_version[0] && !ite->fw_version[1])
		return -ENODATA;

	return sysfs_emit(buf, "%02X%02X\n", ite->fw_version[0],
			  ite->fw_version[1]);
}
static DEVICE_ATTR_RO(firmware_version);

static struct attribute *ucsi_ite_attrs[] = {
	&dev_attr_firmware_version.attr,
	NULL
};
ATTRIBUTE_GROUPS(ucsi_ite);

static struct dentry *ucsi_ite_dbg_root;

/*
 * Raw UCSI command access for diagnostics:
 *   echo 0x20012 > /sys/kernel/debug/ucsi_ite/<dev>/command
 *   cat /sys/kernel/debug/ucsi_ite/<dev>/response
 * The UCSI core has its own debugfs "command" file, but it asks for a
 * 24-byte reply and the core rejects that for a PPM older than UCSI 2.0,
 * so no data-returning command can be issued through it on this chip.
 */
static int ucsi_ite_dbg_cmd_set(void *data, u64 val)
{
	struct ucsi_ite *ite = data;

	mutex_lock(&ite->dbg_lock);
	ite->dbg_cmd = val;
	memset(ite->dbg_data, 0, sizeof(ite->dbg_data));
	ite->dbg_ret = ucsi_send_command(ite->ucsi, val, ite->dbg_data,
					 sizeof(ite->dbg_data));
	mutex_unlock(&ite->dbg_lock);

	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(ucsi_ite_dbg_cmd_fops, NULL, ucsi_ite_dbg_cmd_set,
			 "0x%llx\n");

static int ucsi_ite_dbg_resp_show(struct seq_file *s, void *unused)
{
	struct ucsi_ite *ite = s->private;

	mutex_lock(&ite->dbg_lock);
	seq_printf(s, "cmd 0x%llx ret %d data %*ph\n", ite->dbg_cmd,
		   ite->dbg_ret, (int)sizeof(ite->dbg_data), ite->dbg_data);
	mutex_unlock(&ite->dbg_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ucsi_ite_dbg_resp);

static void ucsi_ite_destroy(void *data)
{
	struct ucsi_ite *ite = data;

	debugfs_remove_recursive(ite->dbg);
	ite->dbg = NULL;

	if (ite->registered)
		ucsi_unregister(ite->ucsi);
	ucsi_destroy(ite->ucsi);
}

static int ucsi_ite_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ucsi_ite *ite;
	u32 cci;
	int ret;

	if (client->irq <= 0)
		return dev_err_probe(dev, -ENODEV, "no IRQ provided\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "adapter does not support I2C transfers\n");

	ite = devm_kzalloc(dev, sizeof(*ite), GFP_KERNEL);
	if (!ite)
		return -ENOMEM;

	ite->client = client;
	mutex_init(&ite->event_lock);
	mutex_init(&ite->received_lock);
	mutex_init(&ite->dbg_lock);
	INIT_DELAYED_WORK(&ite->irq_rearm_work, ucsi_ite_irq_rearm);
	i2c_set_clientdata(client, ite);

	/*
	 * Firmware version, read the same way as the vendor flash tool: two
	 * bytes, major then minor, shown as "0206" for V0206. Not fatal; the
	 * UCSI interface works without it.
	 */
	ret = ucsi_ite_read(ite, ITE_REG_FW_VERSION, ite->fw_version,
			    sizeof(ite->fw_version));
	if (ret) {
		memset(ite->fw_version, 0, sizeof(ite->fw_version));
		dev_warn(dev, "firmware version read failed: %d\n", ret);
	} else {
		dev_info(dev, "firmware %02X%02X\n", ite->fw_version[0],
			 ite->fw_version[1]);
	}

	ite->ucsi = ucsi_create(dev, &ucsi_ite_ops);
	if (IS_ERR(ite->ucsi))
		return dev_err_probe(dev, PTR_ERR(ite->ucsi),
				     "failed to create UCSI interface\n");

	ret = devm_add_action_or_reset(dev, ucsi_ite_destroy, ite);
	if (ret)
		return ret;

	ucsi_set_drvdata(ite->ucsi, ite);

	ret = devm_request_threaded_irq(dev, client->irq, NULL,
					ucsi_ite_irq, IRQF_ONESHOT,
					dev_name(dev), ite);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ\n");

	ret = devm_add_action_or_reset(dev, ucsi_ite_stop_rearm, ite);
	if (ret)
		return ret;

	ret = ucsi_ite_process_event(ite, &cci);
	if (ret < 0)
		dev_warn(dev, "initial event processing failed: %d\n", ret);

	ret = ucsi_register(ite->ucsi);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register UCSI interface\n");

	ite->registered = true;

	ite->dbg = debugfs_create_dir(dev_name(dev), ucsi_ite_dbg_root);
	debugfs_create_file("command", 0200, ite->dbg, ite,
			    &ucsi_ite_dbg_cmd_fops);
	debugfs_create_file("response", 0400, ite->dbg, ite,
			    &ucsi_ite_dbg_resp_fops);

	return 0;
}

static int ucsi_ite_suspend(struct device *dev)
{
	struct ucsi_ite *ite = dev_get_drvdata(dev);
	int ret;

	disable_irq(ite->client->irq);
	ret = ucsi_suspend(ite->ucsi);
	if (ret)
		enable_irq(ite->client->irq);

	return ret;
}

static int ucsi_ite_resume(struct device *dev)
{
	struct ucsi_ite *ite = dev_get_drvdata(dev);

	enable_irq(ite->client->irq);
	return ucsi_resume(ite->ucsi);
}

static DEFINE_SIMPLE_DEV_PM_OPS(ucsi_ite_pm, ucsi_ite_suspend,
				ucsi_ite_resume);

static const struct acpi_device_id ucsi_ite_acpi_ids[] = {
	{ "ITE8853" },
	{ "ITE8800" },
	{ "ITE8801" },
	{ "ITE8802" },
	{ "ITE8803" },
	{ "ITE8804" },
	{ "ITE8805" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, ucsi_ite_acpi_ids);

static struct i2c_driver ucsi_ite_driver = {
	.driver = {
		.name = "ucsi_ite",
		.acpi_match_table = ucsi_ite_acpi_ids,
		.pm = pm_sleep_ptr(&ucsi_ite_pm),
		.dev_groups = ucsi_ite_groups,
	},
	.probe = ucsi_ite_probe,
};

static int __init ucsi_ite_init(void)
{
	int ret;

	ucsi_ite_dbg_root = debugfs_create_dir("ucsi_ite", NULL);
	ret = i2c_add_driver(&ucsi_ite_driver);
	if (ret)
		debugfs_remove_recursive(ucsi_ite_dbg_root);
	return ret;
}
module_init(ucsi_ite_init);

static void __exit ucsi_ite_exit(void)
{
	i2c_del_driver(&ucsi_ite_driver);
	debugfs_remove_recursive(ucsi_ite_dbg_root);
}
module_exit(ucsi_ite_exit);

MODULE_AUTHOR("Edward Blair <edward.blair@gmail.com>");
MODULE_DESCRIPTION("UCSI I2C transport driver for ITE885x USB-C controllers");
MODULE_LICENSE("GPL");
