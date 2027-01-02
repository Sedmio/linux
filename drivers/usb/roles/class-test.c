// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for USB Role Switch class lifetime synchronization.
 */
#include <kunit/device.h>
#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>

static void role_test_remove_swnode(void *data)
{
	fwnode_remove_software_node(data);
}

static void role_test_put_sw(void *data)
{
	usb_role_switch_put(data);
}

static void role_test_devm_unregister(void *data)
{
	usb_role_switch_unregister(data);
}

struct role_test_priv {
	int *set_calls;
	int *get_calls;
	enum usb_role role;
};

static int role_test_set(struct usb_role_switch *sw, enum usb_role role)
{
	struct role_test_priv *priv = usb_role_switch_get_drvdata(sw);

	(*priv->set_calls)++;
	priv->role = role;
	return 0;
}

static enum usb_role role_test_get(struct usb_role_switch *sw)
{
	struct role_test_priv *priv = usb_role_switch_get_drvdata(sw);

	(*priv->get_calls)++;
	return priv->role;
}

/*
 * Unbinding a role-switch provider frees its devm drvdata and clears
 * parent->driver while a consumer still holds a usb_role_switch handle.
 * Subsequent set/get calls must return -EOPNOTSUPP / USB_ROLE_NONE without
 * invoking callbacks on freed drvdata, lookup must return NULL, and put()
 * must clean up without touching parent->driver.
 */
static void usb_role_switch_unbind_after_get_test(struct kunit *test)
{
	struct usb_role_switch_desc desc = {
		.set = role_test_set,
		.get = role_test_get,
		.name = "usb-role-unbind-test",
	};
	struct fwnode_handle *fwnode;
	struct role_test_priv *priv;
	struct usb_role_switch *sw_dev, *sw;
	struct device *dev;
	int set_calls = 0, get_calls = 0;

	fwnode = fwnode_create_software_node(NULL, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fwnode);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, role_test_remove_swnode,
						  fwnode),
			0);

	dev = kunit_device_register(test, "usb-role-unbind-dev");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dev->driver);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	priv->set_calls = &set_calls;
	priv->get_calls = &get_calls;
	priv->role = USB_ROLE_NONE;

	desc.fwnode = fwnode;
	desc.driver_data = priv;
	sw_dev = usb_role_switch_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw_dev);
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dev, role_test_devm_unregister,
						 sw_dev),
			0);

	sw = usb_role_switch_find_by_fwnode(fwnode);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, role_test_put_sw, sw),
			0);

	KUNIT_EXPECT_EQ(test, usb_role_switch_set_role(sw, USB_ROLE_HOST), 0);
	KUNIT_EXPECT_EQ(test, set_calls, 1);
	KUNIT_EXPECT_EQ(test, usb_role_switch_get_role(sw), USB_ROLE_HOST);
	KUNIT_EXPECT_EQ(test, get_calls, 1);

	/* Simulate provider unbind: unregisters switch, frees priv, clears dev->driver. */
	kunit_device_unregister(test, dev);

	KUNIT_EXPECT_EQ(test, usb_role_switch_set_role(sw, USB_ROLE_DEVICE),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, set_calls, 1);
	KUNIT_EXPECT_EQ(test, usb_role_switch_get_role(sw), USB_ROLE_NONE);
	KUNIT_EXPECT_EQ(test, get_calls, 1);
	KUNIT_EXPECT_NULL(test, usb_role_switch_find_by_fwnode(fwnode));
}

struct role_drain_ctx {
	struct usb_role_switch *sw;
	struct usb_role_switch *sw_dev;
	struct completion entered;
	struct completion release;
	struct completion op_done;
	struct completion unreg_done;
	struct work_struct op_work;
	struct work_struct unreg_work;
	int set_ret;
	enum usb_role get_ret;
	bool test_get;
};

static int role_drain_set(struct usb_role_switch *sw, enum usb_role role)
{
	struct role_drain_ctx *ctx = usb_role_switch_get_drvdata(sw);

	complete(&ctx->entered);
	wait_for_completion_timeout(&ctx->release, msecs_to_jiffies(5000));
	return 0;
}

static enum usb_role role_drain_get(struct usb_role_switch *sw)
{
	struct role_drain_ctx *ctx = usb_role_switch_get_drvdata(sw);

	complete(&ctx->entered);
	wait_for_completion_timeout(&ctx->release, msecs_to_jiffies(5000));
	return USB_ROLE_HOST;
}

static void role_drain_op_work(struct work_struct *work)
{
	struct role_drain_ctx *ctx = container_of(work, struct role_drain_ctx,
						  op_work);

	if (ctx->test_get)
		ctx->get_ret = usb_role_switch_get_role(ctx->sw);
	else
		ctx->set_ret = usb_role_switch_set_role(ctx->sw, USB_ROLE_HOST);
	complete(&ctx->op_done);
}

static void role_drain_unreg_work(struct work_struct *work)
{
	struct role_drain_ctx *ctx = container_of(work, struct role_drain_ctx,
						  unreg_work);

	usb_role_switch_unregister(ctx->sw_dev);
	complete(&ctx->unreg_done);
}

static void role_drain_cleanup(void *data)
{
	struct role_drain_ctx *ctx = data;

	complete_all(&ctx->release);
	flush_work(&ctx->op_work);
	flush_work(&ctx->unreg_work);
}

static void role_test_unregister_drains_op(struct kunit *test, bool test_get)
{
	struct usb_role_switch_desc desc = {
		.set = role_drain_set,
		.get = role_drain_get,
		.name = test_get ? "usb-role-drain-get" : "usb-role-drain-set",
	};
	struct fwnode_handle *fwnode;
	struct role_drain_ctx *ctx;
	struct device *dev;

	fwnode = fwnode_create_software_node(NULL, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fwnode);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, role_test_remove_swnode,
						  fwnode),
			0);

	dev = kunit_device_register(test, "usb-role-drain-dev");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->entered);
	init_completion(&ctx->release);
	init_completion(&ctx->op_done);
	init_completion(&ctx->unreg_done);
	INIT_WORK(&ctx->op_work, role_drain_op_work);
	INIT_WORK(&ctx->unreg_work, role_drain_unreg_work);
	ctx->test_get = test_get;

	desc.fwnode = fwnode;
	desc.driver_data = ctx;
	ctx->sw_dev = usb_role_switch_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->sw_dev);

	ctx->sw = usb_role_switch_find_by_fwnode(fwnode);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->sw);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, role_test_put_sw,
						  ctx->sw),
			0);
	/* Register after role_test_put_sw so LIFO drains workers before put(). */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, role_drain_cleanup, ctx),
			0);

	schedule_work(&ctx->op_work);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ctx->entered,
						    msecs_to_jiffies(2000)),
			0UL);

	schedule_work(&ctx->unreg_work);
	/* Unregister must block until the in-flight callback returns. */
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&ctx->unreg_done,
						    msecs_to_jiffies(50)),
			0UL);

	complete(&ctx->release);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ctx->op_done,
						    msecs_to_jiffies(2000)),
			0UL);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ctx->unreg_done,
						    msecs_to_jiffies(2000)),
			0UL);

	if (test_get) {
		KUNIT_EXPECT_EQ(test, ctx->get_ret, USB_ROLE_HOST);
		KUNIT_EXPECT_EQ(test, usb_role_switch_get_role(ctx->sw),
				USB_ROLE_NONE);
	} else {
		KUNIT_EXPECT_EQ(test, ctx->set_ret, 0);
		KUNIT_EXPECT_EQ(test,
				usb_role_switch_set_role(ctx->sw,
							 USB_ROLE_DEVICE),
				-EOPNOTSUPP);
	}
}

static void usb_role_switch_unregister_drains_set_test(struct kunit *test)
{
	role_test_unregister_drains_op(test, false);
}

static void usb_role_switch_unregister_drains_get_test(struct kunit *test)
{
	role_test_unregister_drains_op(test, true);
}

static void role_test_bare_dev_release(struct device *dev)
{
	kfree(dev);
}

static void role_test_bare_dev_unregister(void *data)
{
	device_unregister(data);
}

/*
 * Registering a switch under a parent with parent->driver == NULL must not
 * dereference parent->driver->owner.
 */
static void usb_role_switch_driverless_parent_test(struct kunit *test)
{
	int set_calls = 0, get_calls = 0;
	struct role_test_priv priv = {
		.set_calls = &set_calls,
		.get_calls = &get_calls,
		.role = USB_ROLE_NONE,
	};
	struct usb_role_switch_desc desc = {
		.set = role_test_set,
		.get = role_test_get,
		.driver_data = &priv,
		.name = "usb-role-driverless-test",
	};
	struct usb_role_switch *sw;
	struct device *dev;
	int ret;

	dev = kzalloc_obj(*dev);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->release = role_test_bare_dev_release;
	dev_set_name(dev, "usb-role-driverless-parent");
	ret = device_register(dev);
	if (ret)
		put_device(dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  role_test_bare_dev_unregister,
						  dev),
			0);
	KUNIT_ASSERT_NULL(test, dev->driver);

	sw = usb_role_switch_register(dev, &desc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, sw);
	KUNIT_EXPECT_EQ(test, usb_role_switch_set_role(sw, USB_ROLE_HOST), 0);
	KUNIT_EXPECT_EQ(test, usb_role_switch_get_role(sw), USB_ROLE_HOST);
	KUNIT_EXPECT_EQ(test, set_calls, 1);
	KUNIT_EXPECT_EQ(test, get_calls, 1);
	usb_role_switch_unregister(sw);
}

static struct kunit_case usb_role_switch_test_cases[] = {
	KUNIT_CASE(usb_role_switch_unbind_after_get_test),
	KUNIT_CASE(usb_role_switch_unregister_drains_set_test),
	KUNIT_CASE(usb_role_switch_unregister_drains_get_test),
	KUNIT_CASE(usb_role_switch_driverless_parent_test),
	{}
};

static struct kunit_suite usb_role_switch_test_suite = {
	.name = "usb-role-switch",
	.test_cases = usb_role_switch_test_cases,
};

kunit_test_suite(usb_role_switch_test_suite);

MODULE_DESCRIPTION("KUnit tests for USB Role Switch class");
MODULE_LICENSE("GPL");
