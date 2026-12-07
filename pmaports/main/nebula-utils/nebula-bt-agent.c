// SPDX-License-Identifier: MIT
/*
 * nebula-bt-agent: BlueZ agent for the projector's Bluetooth speaker mode.
 *
 * The projector has no way to show or type a PIN, so, like the stock
 * firmware, it accepts every pairing ("Just Works") and every audio
 * connection, marks paired devices trusted, and keeps the adapter
 * discoverable and pairable.  Runs as root (OpenRC service nebula-bt-agent).
 */
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

#define AGENT_PATH "/org/nebula/agent"

static const char introspection[] =
	"<node><interface name='org.bluez.Agent1'>"
	"<method name='Release'/>"
	"<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
	"<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
	"<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>"
	"<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
	"<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
	"<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='Cancel'/>"
	"</interface></node>";

static GDBusConnection *bus;

static void set_property(const char *path, const char *iface, const char *name,
			 GVariant *value)
{
	GError *err = NULL;
	GVariant *r = g_dbus_connection_call_sync(bus, "org.bluez", path,
		"org.freedesktop.DBus.Properties", "Set",
		g_variant_new("(ssv)", iface, name, value), NULL,
		G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
	if (r)
		g_variant_unref(r);
	if (err) {
		fprintf(stderr, "set %s %s: %s\n", path, name, err->message);
		g_error_free(err);
	}
}

static void trust(const char *device)
{
	set_property(device, "org.bluez.Device1", "Trusted", g_variant_new_boolean(TRUE));
}

static void agent_call(GDBusConnection *c, const gchar *sender, const gchar *path,
		       const gchar *iface, const gchar *method, GVariant *params,
		       GDBusMethodInvocation *inv, gpointer data)
{
	const char *device = NULL;
	GVariant *first = g_variant_n_children(params) ?
		g_variant_get_child_value(params, 0) : NULL;

	if (first && g_variant_is_of_type(first, G_VARIANT_TYPE_OBJECT_PATH))
		device = g_variant_get_string(first, NULL);
	printf("%s %s\n", method, device ? device : "");
	fflush(stdout);

	if (!strcmp(method, "RequestPinCode")) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", "0000"));
	} else if (!strcmp(method, "RequestPasskey")) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", 0));
	} else {
		/* Confirmation, authorisation, service authorisation: accept. */
		if (device && (!strcmp(method, "RequestConfirmation") ||
			       !strcmp(method, "RequestAuthorization") ||
			       !strcmp(method, "AuthorizeService")))
			trust(device);
		g_dbus_method_invocation_return_value(inv, NULL);
	}
	if (first)
		g_variant_unref(first);
}

static const GDBusInterfaceVTable vtable = { agent_call, NULL, NULL };

static void adapter_setup(void)
{
	/* Stay visible and pairable for as long as the agent runs. */
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "DiscoverableTimeout", g_variant_new_uint32(0));
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "PairableTimeout", g_variant_new_uint32(0));
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(TRUE));
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "Alias", g_variant_new_string("Nebula Capsule II"));
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "Pairable", g_variant_new_boolean(TRUE));
	set_property("/org/bluez/hci0", "org.bluez.Adapter1", "Discoverable", g_variant_new_boolean(TRUE));
}

static gboolean register_agent(gpointer unused)
{
	GError *err = NULL;
	GVariant *r = g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
		"org.bluez.AgentManager1", "RegisterAgent",
		g_variant_new("(os)", AGENT_PATH, "NoInputNoOutput"), NULL,
		G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);

	if (!r) {
		fprintf(stderr, "RegisterAgent: %s (retrying)\n", err->message);
		g_error_free(err);
		return G_SOURCE_CONTINUE;
	}
	g_variant_unref(r);
	r = g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
		"org.bluez.AgentManager1", "RequestDefaultAgent",
		g_variant_new("(o)", AGENT_PATH), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
	if (r)
		g_variant_unref(r);
	adapter_setup();
	printf("agent registered\n");
	fflush(stdout);
	return G_SOURCE_REMOVE;
}

/* bluetoothd restarted: register again. */
static void bluez_appeared(GDBusConnection *c, const gchar *name, const gchar *owner, gpointer d)
{
	if (register_agent(NULL) == G_SOURCE_CONTINUE)
		g_timeout_add_seconds(1, register_agent, NULL);
}

int main(void)
{
	GError *err = NULL;
	GDBusNodeInfo *info;

	bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
	if (!bus) {
		fprintf(stderr, "system bus: %s\n", err->message);
		return 1;
	}
	info = g_dbus_node_info_new_for_xml(introspection, NULL);
	g_dbus_connection_register_object(bus, AGENT_PATH, info->interfaces[0],
					  &vtable, NULL, NULL, NULL);
	g_bus_watch_name_on_connection(bus, "org.bluez", G_BUS_NAME_WATCHER_FLAGS_NONE,
				       bluez_appeared, NULL, NULL, NULL);
	g_main_loop_run(g_main_loop_new(NULL, FALSE));
	return 0;
}
