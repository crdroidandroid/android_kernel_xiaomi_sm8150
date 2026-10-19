// SPDX-License-Identifier: GPL-2.0-only
/*
 * Panel event notifier: lets clients such as touch controllers follow the
 * power state of a DRM panel. The display driver calls
 * panel_event_notification_trigger() around its atomic commits; every
 * client registered for that tag and panel is called synchronously from
 * the trigger, so handlers may sleep but must not register or unregister
 * clients themselves.
 *
 * A client registered with panel == NULL matches every panel of its tag.
 */

#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/soc/qcom/panel_event_notifier.h>

struct panel_event_client {
	struct list_head node;
	enum panel_event_notifier_tag tag;
	enum panel_event_notifier_client client;
	struct drm_panel *panel;
	panel_event_notifier_handler handler;
	void *pvt_data;
};

static LIST_HEAD(panel_event_clients);
static DEFINE_MUTEX(panel_event_lock);

void *panel_event_notifier_register(enum panel_event_notifier_tag tag,
		enum panel_event_notifier_client client_handle,
		struct drm_panel *panel,
		panel_event_notifier_handler notif_handler, void *pvt_data)
{
	struct panel_event_client *c;

	if (tag <= PANEL_EVENT_NOTIFICATION_NONE ||
	    tag >= PANEL_EVENT_NOTIFICATION_MAX ||
	    client_handle >= PANEL_EVENT_NOTIFIER_CLIENT_MAX || !notif_handler)
		return ERR_PTR(-EINVAL);

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	c->tag = tag;
	c->client = client_handle;
	c->panel = panel;
	c->handler = notif_handler;
	c->pvt_data = pvt_data;

	mutex_lock(&panel_event_lock);
	list_add_tail(&c->node, &panel_event_clients);
	mutex_unlock(&panel_event_lock);

	return c;
}
EXPORT_SYMBOL_GPL(panel_event_notifier_register);

void panel_event_notifier_unregister(void *cookie)
{
	struct panel_event_client *c = cookie;

	if (IS_ERR_OR_NULL(c))
		return;

	mutex_lock(&panel_event_lock);
	list_del(&c->node);
	mutex_unlock(&panel_event_lock);

	kfree(c);
}
EXPORT_SYMBOL_GPL(panel_event_notifier_unregister);

void panel_event_notification_trigger(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification)
{
	struct panel_event_client *c;

	if (!notification)
		return;

	mutex_lock(&panel_event_lock);
	list_for_each_entry(c, &panel_event_clients, node) {
		if (c->tag != tag)
			continue;
		if (c->panel && c->panel != notification->panel)
			continue;
		c->handler(tag, notification, c->pvt_data);
	}
	mutex_unlock(&panel_event_lock);
}
EXPORT_SYMBOL_GPL(panel_event_notification_trigger);
