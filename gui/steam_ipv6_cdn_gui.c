/*
 * steam_ipv6_cdn_gui.c —— Steam IPv6 CDN 的 GTK4 / libadwaita 前端
 *
 * 界面按 GNOME HIG（libadwaita）来：工具条 + 偏好页，主界面一行 AdwActionRow
 * 右侧挂 GtkSwitch，日志在可滚动文本区。
 *
 * 服务只有一条管线：systemd 的 steam-ipv6-cdn.service。
 * 这个程序不监听端口、不碰 hosts，只通过 control.sock 和服务对话，
 * 外加 systemctl is-enabled / enable 管理应用服务本身。
 */

#include <adwaita.h>
#include <glib/gstdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>

typedef struct {
	AdwApplication *app;
	AdwApplicationWindow *window;
	AdwActionRow *row;
	GtkSwitch *sw;
	GtkTextView *log;

	gboolean guard;
	gboolean checking;
	int ui_state; /* 0=stopped 1=starting 2=running 3=stopping */

	guint poll_id;
	int interval_ms;
	gboolean check_on_start;
	gboolean auto_start;
	gboolean auto_stop;
	gboolean enabled;
	gboolean show_log;
	gboolean has_systemd;
	GSubprocess *fallback_proc;
	gchar *staged_cli;
	guint fallback_tries;
	AdwSwitchRow *enable_row;
	GtkWidget *log_group;
} App;

static App *state;

static gboolean poll_state (gpointer data);
static gchar *cli_path (void);
static gchar *stage_cli (void);
static void on_inject_done (GObject *source, GAsyncResult *res, gpointer data);

static gchar *
config_path (void)
{
	return g_build_filename (g_get_user_config_dir (), "steam-ipv6-cdn", "gui.conf", NULL);
}

static void
config_load (App *a)
{
	a->interval_ms = 2000;
	a->check_on_start = FALSE;
	a->show_log = TRUE;

	gchar *path = config_path ();
	GKeyFile *kf = g_key_file_new ();
	if (g_key_file_load_from_file (kf, path, G_KEY_FILE_NONE, NULL)) {
		int iv = g_key_file_get_integer (kf, "gui", "interval-ms", NULL);
		if (iv >= 500 && iv <= 60000)
			a->interval_ms = iv;
		a->check_on_start = g_key_file_get_boolean (kf, "gui", "check-on-start", NULL);
		a->auto_start = g_key_file_get_boolean (kf, "gui", "auto-start", NULL);
		a->auto_stop = g_key_file_get_boolean (kf, "gui", "auto-stop", NULL);
		a->show_log = !g_key_file_has_key (kf, "gui", "show-log", NULL) ||
			      g_key_file_get_boolean (kf, "gui", "show-log", NULL);
	}
	g_key_file_free (kf);
	g_free (path);
}

static void
config_save (App *a)
{
	gchar *path = config_path ();
	gchar *dir = g_path_get_dirname (path);
	g_mkdir_with_parents (dir, 0755);

	GKeyFile *kf = g_key_file_new ();
	g_key_file_set_integer (kf, "gui", "interval-ms", a->interval_ms);
	g_key_file_set_boolean (kf, "gui", "check-on-start", a->check_on_start);
	g_key_file_set_boolean (kf, "gui", "auto-start", a->auto_start);
	g_key_file_set_boolean (kf, "gui", "auto-stop", a->auto_stop);
	g_key_file_set_boolean (kf, "gui", "show-log", a->show_log);
	g_key_file_save_to_file (kf, path, NULL);
	g_key_file_free (kf);

	g_free (dir);
	g_free (path);
}

/* 直接和服务说话：/run/steam-ipv6-cdn/control.sock */
static gboolean
service_cmd (const char *cmd, char *out, size_t n)
{
	int fd = socket (AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return FALSE;

	struct sockaddr_un sa = { 0 };
	sa.sun_family = AF_UNIX;
	g_strlcpy (sa.sun_path, "/run/steam-ipv6-cdn/control.sock", sizeof sa.sun_path);

	gboolean ok = FALSE;
	if (connect (fd, (struct sockaddr *) &sa, sizeof sa) == 0) {
		if (write (fd, cmd, strlen (cmd)) > 0) {
			ssize_t r = read (fd, out, n - 1);
			if (r > 0) {
				out[r] = '\0';
				g_strchomp (out);
				ok = TRUE;
			}
		}
	}
	close (fd);
	return ok;
}

static void
append_log (App *a, const char *line)
{
	GtkTextBuffer *buf = gtk_text_view_get_buffer (a->log);
	GtkTextIter end;

	gtk_text_buffer_get_end_iter (buf, &end);
	gtk_text_buffer_insert (buf, &end, line, -1);
	gtk_text_buffer_insert (buf, &end, "\n", -1);

	GtkTextMark *mark = gtk_text_buffer_create_mark (buf, NULL, &end, FALSE);
	gtk_text_view_scroll_mark_onscreen (a->log, mark);

	/* 双击启动时没有终端，留一份到文件里 */
	gchar *dir = g_build_filename (g_get_user_cache_dir (), "steam-ipv6-cdn", NULL);
	g_mkdir_with_parents (dir, 0755);
	gchar *path = g_build_filename (dir, "gui.log", NULL);
	FILE *f = fopen (path, "a");
	if (f != NULL) {
		fprintf (f, "%s\n", line);
		fclose (f);
	}
	g_free (path);
	g_free (dir);
}

static void
set_state_text (App *a, const char *text)
{
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (a->row), text);
}

static void
set_switch_enabled (App *a, gboolean enabled)
{
	gtk_widget_set_sensitive (GTK_WIDGET (a->sw), enabled);
}

static void
show_error (App *a, const char *message)
{
	AdwDialog *dialog = adw_alert_dialog_new ("%s", message);
	adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "close", "关闭");
	adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "close");
	adw_dialog_present (dialog, GTK_WIDGET (a->window));
}

static void
sync_switch (App *a, gboolean on)
{
	if (gtk_switch_get_active (a->sw) == on)
		return;
	a->guard = TRUE;
	gtk_switch_set_active (a->sw, on);
	a->guard = FALSE;
}


static gboolean
service_enabled (void)
{
	GError *err = NULL;
	const gchar *argv[] = { "systemctl", "is-enabled", "--quiet", "steam-ipv6-cdn", NULL };
	GSubprocess *proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_NONE, &err);
	if (proc == NULL) {
		if (err != NULL)
			g_clear_error (&err);
		return FALSE;
	}
	gboolean ok = g_subprocess_wait_check (proc, NULL, NULL);
	g_object_unref (proc);
	return ok;
}

/* 状态直接问服务，连不上再看它有没有 enable */
static gboolean
poll_state (gpointer data)
{
	App *a = data;
	char buf[256];

	if (!service_cmd ("status\n", buf, sizeof buf)) {
		if (!a->has_systemd) {
			set_state_text (a, a->fallback_proc != NULL ? "启动中…" : "服务未运行");
			set_switch_enabled (a, TRUE);
			sync_switch (a, FALSE);
			return G_SOURCE_CONTINUE;
		}
		a->enabled = service_enabled ();
		if (!a->enabled) {
			set_state_text (a, "服务尚未启用，请到首选项启用");
			set_switch_enabled (a, FALSE);
		} else {
			set_state_text (a, "服务正常，待启动");
			set_switch_enabled (a, TRUE);
		}
		sync_switch (a, FALSE);
		return G_SOURCE_CONTINUE;
	}

	set_switch_enabled (a, TRUE);

	if (g_str_has_prefix (buf, "state on")) {
		const char *extra = buf + strlen ("state on ");
		char *rate = NULL, *conn = NULL;
		if (g_str_has_prefix (extra, "rate=")) {
			char **parts = g_strsplit (extra, " ", 3);
			if (parts[0] != NULL)
				rate = parts[0] + strlen ("rate=");
			if (parts[1] != NULL && g_str_has_prefix (parts[1], "conn="))
				conn = parts[1] + strlen ("conn=");
			if (rate != NULL && conn != NULL) {
				char *msg = g_strdup_printf ("%s/s   %s 个连接", rate, conn);
				set_state_text (a, msg);
				g_free (msg);
			} else {
				set_state_text (a, "服务运行中");
			}
			g_strfreev (parts);
		} else {
			set_state_text (a, "服务运行中");
		}
		sync_switch (a, TRUE);
	} else {
		set_state_text (a, "服务正常，待启动");
		sync_switch (a, FALSE);
	}
	return G_SOURCE_CONTINUE;
}






static gboolean
fallback_ready (gpointer data)
{
	App *a = data;
	char buf[128];

	if (service_cmd ("status\n", buf, sizeof buf)) {
		service_cmd ("on\n", buf, sizeof buf);
		a->fallback_tries = 0;
		poll_state (a);
		return G_SOURCE_REMOVE;
	}

	if (++a->fallback_tries > 20) {
		a->fallback_tries = 0;
		show_error (a, "serve 没有起来，看看日志");
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void
start_fallback (App *a)
{
	if (a->fallback_proc != NULL)
		return;

	gchar *cli = cli_path ();
	gchar *cmd = g_strdup_printf ("exec '%s' serve", cli);
	const gchar *argv[] = { "pkexec", "sh", "-c", cmd, NULL };
	GError *err = NULL;

	a->fallback_proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
						     G_SUBPROCESS_FLAGS_STDERR_MERGE, &err);
	g_free (cli);
	g_free (cmd);

	if (a->fallback_proc == NULL) {
		append_log (a, err != NULL ? err->message : "无法启动 serve");
		g_clear_error (&err);
		return;
	}

	set_state_text (a, "启动中…");
	a->fallback_tries = 0;
	g_timeout_add (500, fallback_ready, a);
}

static void
stop_fallback (App *a)
{
	if (a->fallback_proc == NULL)
		return;

	char buf[64];
	service_cmd ("off\n", buf, sizeof buf);
	g_subprocess_send_signal (a->fallback_proc, SIGTERM);
	g_clear_object (&a->fallback_proc);
}

static void
on_switch (GtkSwitch *sw, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;

	if (a->guard)
		return;

	gboolean on = gtk_switch_get_active (sw);

	if (!a->has_systemd) {
		if (on)
			start_fallback (a);
		else
			stop_fallback (a);
		return;
	}

	char buf[64];
	if (!service_cmd (on ? "on\n" : "off\n", buf, sizeof buf))
		show_error (a, "服务没有响应（control.sock 连不上）");
	poll_state (a);
}

static void
on_check_done (GObject *source, GAsyncResult *res, gpointer data)
{
	App *a = data;
	GError *err = NULL;
	GBytes *out = NULL;

	if (g_subprocess_communicate_finish (G_SUBPROCESS (source), res, &out, NULL, &err)) {
		gsize len = 0;
		const char *text = g_bytes_get_data (out, &len);
		if (text != NULL && len > 0) {
			char **lines = g_strsplit (text, "\n", -1);
			for (int i = 0; lines[i] != NULL; i++)
				if (*lines[i] != '\0')
					append_log (a, lines[i]);
			g_strfreev (lines);
		}
	} else {
		append_log (a, err != NULL ? err->message : "检查失败");
		g_clear_error (&err);
	}
	if (out != NULL)
		g_bytes_unref (out);
	g_object_unref (source);
}

static void
on_check (GtkButton *button, gpointer data)
{
	App *a = data;
	(void) button;

	GError *err = NULL;
	const gchar *argv[] = { "/usr/bin/steam_ipv6_cdn", "check", NULL };
	GSubprocess *proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
						    G_SUBPROCESS_FLAGS_STDERR_MERGE, &err);
	if (proc == NULL) {
		append_log (a, err != NULL ? err->message : "无法运行 check");
		g_clear_error (&err);
		return;
	}
	append_log (a, "$ steam_ipv6_cdn check");
	g_subprocess_communicate_async (proc, NULL, NULL, on_check_done, a);
}

static void
on_clear_log (GtkButton *button, gpointer data)
{
	App *a = data;
	(void) button;
	GtkTextBuffer *buf = gtk_text_view_get_buffer (a->log);
	gtk_text_buffer_set_text (buf, "", 0);
}

static void
on_interval_changed (AdwComboRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;

	static const int values[] = { 1000, 2000, 5000 };
	guint idx = adw_combo_row_get_selected (row);
	if (idx >= G_N_ELEMENTS (values))
		return;

	a->interval_ms = values[idx];
	if (a->poll_id != 0)
		g_source_remove (a->poll_id);
	a->poll_id = g_timeout_add (a->interval_ms, poll_state, a);
	config_save (a);
}

static void
on_check_on_start_changed (AdwSwitchRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;
	a->check_on_start = adw_switch_row_get_active (row);
	config_save (a);
}



/* 没有 systemd 时退回直接跑 serve */
static gboolean
has_systemd (void)
{
	return g_file_test ("/run/systemd/system", G_FILE_TEST_IS_DIR) &&
	       g_find_program_in_path ("systemctl") != NULL;
}

/* 包安装的 unit 在 /usr/lib，AppImage 场景没有 unit 时按下面这份注入 */
static gboolean
unit_exists (void)
{
	return g_file_test ("/usr/lib/systemd/system/steam-ipv6-cdn.service", G_FILE_TEST_EXISTS) ||
	       g_file_test ("/lib/systemd/system/steam-ipv6-cdn.service", G_FILE_TEST_EXISTS) ||
	       g_file_test ("/etc/systemd/system/steam-ipv6-cdn.service", G_FILE_TEST_EXISTS);
}

/* GUI 旁边就是 CLI（AppImage 里两个二进制在同一目录） */
static gchar *
cli_path (void)
{
	char exe[4096];
	ssize_t n = readlink ("/proc/self/exe", exe, sizeof exe - 1);
	if (n > 0) {
		exe[n] = '\0';
		gchar *dir = g_path_get_dirname (exe);
		gchar *cand = g_build_filename (dir, "steam_ipv6_cdn", NULL);
		g_free (dir);
		if (g_file_test (cand, G_FILE_TEST_IS_EXECUTABLE))
			return cand;
		g_free (cand);
	}
	return g_strdup ("/usr/bin/steam_ipv6_cdn");
}

static void on_inject_done (GObject *source, GAsyncResult *res, gpointer data);

/* 注入交给 CLI 自己：pkexec <cli> install-service */
/* AppImage 用 FUSE 挂在 /tmp/.mount_xxx，root 读不了；先拷一份到 /tmp */
static gchar *
stage_cli (void)
{
	gchar *cli = cli_path ();
	gchar *data = NULL;
	gsize len = 0;

	if (!g_file_get_contents (cli, &data, &len, NULL)) {
		g_free (cli);
		return NULL;
	}
	g_free (cli);

	gchar *tmpl = g_strdup ("/tmp/steam-ipv6-cdn.XXXXXX");
	int fd = g_mkstemp (tmpl);
	if (fd < 0) {
		g_free (data);
		g_free (tmpl);
		return NULL;
	}

	gboolean ok = write (fd, data, len) == (ssize_t)len;
	fchmod (fd, 0755);
	close (fd);
	g_free (data);

	if (!ok) {
		unlink (tmpl);
		g_free (tmpl);
		return NULL;
	}
	return tmpl;
}

static void
inject_service (App *a)
{
	gchar *cli = stage_cli ();
	gchar *pkexec = g_find_program_in_path ("pkexec");
	if (pkexec == NULL || cli == NULL) {
		show_error (a, pkexec == NULL ? "找不到 pkexec" : "无法准备安装文件");
		g_free (pkexec);
		g_free (cli);
		return;
	}
	g_clear_pointer (&a->staged_cli, g_free);
	a->staged_cli = g_strdup (cli);
	const gchar *argv[] = { pkexec, cli, "install-service", NULL };
	GError *err = NULL;

	GSubprocess *proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
						    G_SUBPROCESS_FLAGS_STDERR_MERGE, &err);
	g_free (pkexec);
	g_free (cli);

	if (proc == NULL) {
		show_error (a, err != NULL ? err->message : "无法调用 pkexec");
		append_log (a, err != NULL ? err->message : "无法调用 pkexec");
		g_clear_error (&err);
		return;
	}
	set_state_text (a, "正在注入服务…");
	g_subprocess_communicate_async (proc, NULL, NULL, on_inject_done, a);
}

static void
on_inject_done (GObject *source, GAsyncResult *res, gpointer data)
{
	App *a = data;
	GError *err = NULL;
	GBytes *out = NULL;
	gboolean ok = g_subprocess_communicate_finish (G_SUBPROCESS (source), res, &out, NULL, &err);
	if (ok && !g_subprocess_get_successful (G_SUBPROCESS (source)))
		ok = FALSE;

	if (out != NULL) {
		gsize len = 0;
		const char *text = g_bytes_get_data (out, &len);
		if (text != NULL && len > 0)
			append_log (a, text);
		g_bytes_unref (out);
	}
	g_clear_error (&err);
	g_object_unref (source);

	if (a->staged_cli != NULL) {
		unlink (a->staged_cli);
		g_clear_pointer (&a->staged_cli, g_free);
	}

	if (!ok) {
		a->ui_state = 0;
		a->enabled = FALSE;
		if (a->enable_row != NULL) {
			a->guard = TRUE;
			adw_switch_row_set_active (a->enable_row, FALSE);
			a->guard = FALSE;
		}
		set_state_text (a, "服务注入失败");
		show_error (a, "服务注入失败，详情见日志");
		return;
	}

	append_log (a, "已注入 steam-ipv6-cdn.service 并启用");
	poll_state (a);
}

/* 没有 unit 时：把 CLI 放到 /usr/local/bin，写 unit，enable --now */

static void
on_enable_done (GObject *source, GAsyncResult *res, gpointer data)
{
	App *a = data;
	GError *err = NULL;
	GBytes *out = NULL;
	gboolean ok = g_subprocess_communicate_finish (G_SUBPROCESS (source), res, &out, NULL, &err);
	if (!ok && err != NULL) {
		append_log (a, err->message);
		g_clear_error (&err);
	}
	if (out != NULL)
		g_bytes_unref (out);
	g_object_unref (source);

	a->enabled = service_enabled ();
	if (a->enable_row != NULL) {
		a->guard = TRUE;
		adw_switch_row_set_active (a->enable_row, a->enabled);
		a->guard = FALSE;
	}
	poll_state (a);
}

static void
on_enable_toggled (AdwSwitchRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;

	if (a->guard)
		return;

	gboolean on = adw_switch_row_get_active (row);

	if (on && !unit_exists ()) {
		inject_service (a);
		return;
	}

	const gchar *argv[] = { "pkexec", "systemctl", on ? "enable" : "disable",
			       "--now", "steam-ipv6-cdn", NULL };
	GError *err = NULL;
	GSubprocess *proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
						    G_SUBPROCESS_FLAGS_STDERR_MERGE, &err);
	if (proc == NULL) {
		append_log (a, err != NULL ? err->message : "无法调用 systemctl");
		g_clear_error (&err);
		return;
	}
	g_subprocess_communicate_async (proc, NULL, NULL, on_enable_done, a);
}

static void
on_show_log_changed (AdwSwitchRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;
	a->show_log = adw_switch_row_get_active (row);
	if (a->log_group != NULL)
		gtk_widget_set_visible (a->log_group, a->show_log);
	config_save (a);
}

static void
on_auto_start_changed (AdwSwitchRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;
	a->auto_start = adw_switch_row_get_active (row);
	config_save (a);
}

static void
on_auto_stop_changed (AdwSwitchRow *row, GParamSpec *pspec, gpointer data)
{
	App *a = data;
	(void) pspec;
	a->auto_stop = adw_switch_row_get_active (row);
	config_save (a);
}

static void
on_preferences (GSimpleAction *action, GVariant *param, gpointer data)
{
	App *a = data;
	(void) action;
	(void) param;

	AdwPreferencesDialog *dlg = ADW_PREFERENCES_DIALOG (adw_preferences_dialog_new ());
	AdwPreferencesPage *page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());

	AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
	adw_preferences_group_set_title (group, "常规");

	AdwComboRow *combo = ADW_COMBO_ROW (adw_combo_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (combo), "状态刷新间隔");
	GtkStringList *model = gtk_string_list_new ((const char *[]) { "1 秒", "2 秒", "5 秒", NULL });
	adw_combo_row_set_model (combo, G_LIST_MODEL (model));
	g_object_unref (model);
	guint idx = a->interval_ms == 1000 ? 0 : (a->interval_ms == 5000 ? 2 : 1);
	adw_combo_row_set_selected (combo, idx);
	g_signal_connect (combo, "notify::selected", G_CALLBACK (on_interval_changed), a);
	adw_preferences_group_add (group, GTK_WIDGET (combo));

	AdwSwitchRow *check = ADW_SWITCH_ROW (adw_switch_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (check), "打开时检查域名");
	adw_switch_row_set_active (check, a->check_on_start);
	g_signal_connect (check, "notify::active", G_CALLBACK (on_check_on_start_changed), a);
	adw_preferences_group_add (group, GTK_WIDGET (check));

	AdwSwitchRow *log_row = ADW_SWITCH_ROW (adw_switch_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (log_row), "界面展示日志");
	adw_switch_row_set_active (log_row, a->show_log);
	g_signal_connect (log_row, "notify::active", G_CALLBACK (on_show_log_changed), a);
	adw_preferences_group_add (group, GTK_WIDGET (log_row));

	AdwPreferencesGroup *service_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
	adw_preferences_group_set_title (service_group, "服务");

	AdwSwitchRow *enable_row = ADW_SWITCH_ROW (adw_switch_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (enable_row), "应用服务");
	a->enable_row = enable_row;
	adw_switch_row_set_active (enable_row, service_enabled ());
	g_signal_connect (enable_row, "notify::active", G_CALLBACK (on_enable_toggled), a);
	adw_preferences_group_add (service_group, GTK_WIDGET (enable_row));

	adw_preferences_page_add (page, service_group);

	AdwPreferencesGroup *behavior = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
	adw_preferences_group_set_title (behavior, "行为");

	AdwSwitchRow *auto_start = ADW_SWITCH_ROW (adw_switch_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (auto_start), "打开界面时开启拦截");
	adw_switch_row_set_active (auto_start, a->auto_start);
	g_signal_connect (auto_start, "notify::active", G_CALLBACK (on_auto_start_changed), a);
	adw_preferences_group_add (behavior, GTK_WIDGET (auto_start));

	AdwSwitchRow *auto_stop = ADW_SWITCH_ROW (adw_switch_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (auto_stop), "关闭界面时关闭拦截");
	adw_switch_row_set_active (auto_stop, a->auto_stop);
	g_signal_connect (auto_stop, "notify::active", G_CALLBACK (on_auto_stop_changed), a);
	adw_preferences_group_add (behavior, GTK_WIDGET (auto_stop));

	adw_preferences_page_add (page, group);
	adw_preferences_page_add (page, behavior);

	AdwPreferencesGroup *log_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
	adw_preferences_group_set_title (log_group, "日志");

	AdwActionRow *clear = ADW_ACTION_ROW (adw_action_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (clear), "清空日志");
	GtkWidget *btn = gtk_button_new_with_label ("清空");
	gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
	g_signal_connect (btn, "clicked", G_CALLBACK (on_clear_log), a);
	adw_action_row_add_suffix (clear, btn);
	adw_preferences_group_add (log_group, GTK_WIDGET (clear));

	AdwActionRow *check_row = ADW_ACTION_ROW (adw_action_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (check_row), "检查域名");
	GtkWidget *check_btn = gtk_button_new_with_label ("检查");
	gtk_widget_set_valign (check_btn, GTK_ALIGN_CENTER);
	g_signal_connect (check_btn, "clicked", G_CALLBACK (on_check), a);
	adw_action_row_add_suffix (check_row, check_btn);
	adw_preferences_group_add (log_group, GTK_WIDGET (check_row));

	adw_preferences_page_add (page, log_group);

	if (!a->has_systemd) {
		gtk_widget_set_sensitive (GTK_WIDGET (group), FALSE);
		gtk_widget_set_sensitive (GTK_WIDGET (service_group), FALSE);
		gtk_widget_set_sensitive (GTK_WIDGET (behavior), FALSE);
		gtk_widget_set_sensitive (GTK_WIDGET (log_group), FALSE);

		AdwPreferencesGroup *warn_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
		AdwActionRow *warn = ADW_ACTION_ROW (adw_action_row_new ());
		adw_preferences_row_set_title (ADW_PREFERENCES_ROW (warn), "未找到 systemd");
		adw_action_row_set_subtitle (ADW_ACTION_ROW (warn),
					     "无法调整服务属性，界面已禁用");
		adw_preferences_group_add (warn_group, GTK_WIDGET (warn));
		adw_preferences_page_add (page, warn_group);
	}

	adw_preferences_dialog_add (dlg, page);
	adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (a->window));
}

static void
on_about (GSimpleAction *action, GVariant *param, gpointer data)
{
	App *a = data;
	(void) action;
	(void) param;

	AdwAboutDialog *about = ADW_ABOUT_DIALOG (adw_about_dialog_new ());
	adw_about_dialog_set_application_name (about, "Steam IPv6 CDN");
	adw_about_dialog_set_application_icon (about, "applications-internet");
	adw_about_dialog_set_version (about, "2.0.0");
	adw_about_dialog_set_developer_name (about, "leleya-X");
	adw_about_dialog_set_website (about, "https://github.com/leleya-X/steam-ipv6-cdn");
	adw_about_dialog_set_license_type (about, GTK_LICENSE_MIT_X11);
	adw_about_dialog_set_developers (about, (const char *[]) { "leleya-X", NULL });
	adw_about_dialog_set_issue_url (about, "https://github.com/leleya-X/steam-ipv6-cdn/issues");
	adw_dialog_present (ADW_DIALOG (about), GTK_WIDGET (a->window));
}

static const GActionEntry app_entries[] = {
	{ "preferences", on_preferences, NULL, NULL, NULL, { 0 } },
	{ "about", on_about, NULL, NULL, NULL, { 0 } },
};

static gboolean
on_close_request (GtkWindow *window, gpointer data)
{
	App *a = data;
	(void) window;

	if (a->auto_stop) {
		char buf[64];
		service_cmd ("off\n", buf, sizeof buf);
	}
	return FALSE;
}

static void
on_activate (GtkApplication *app, gpointer data)
{
	App *a = state;
	(void) data;

	if (a->window != NULL) {
		gtk_window_present (GTK_WINDOW (a->window));
		return;
	}

	config_load (a);
	a->has_systemd = has_systemd ();
	g_action_map_add_action_entries (G_ACTION_MAP (app), app_entries,
					 G_N_ELEMENTS (app_entries), a);

	a->window = ADW_APPLICATION_WINDOW (adw_application_window_new (app));
	gtk_window_set_title (GTK_WINDOW (a->window), "Steam IPv6 CDN");

	GtkWidget *toolbar = adw_toolbar_view_new ();
	GtkWidget *header = adw_header_bar_new ();

	GMenu *menu = g_menu_new ();
	g_menu_append (menu, "首选项", "app.preferences");
	g_menu_append (menu, "关于 Steam IPv6 CDN", "app.about");
	GtkWidget *menu_btn = gtk_menu_button_new ();
	gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu_btn), "open-menu-symbolic");
	gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (menu_btn), G_MENU_MODEL (menu));
	g_object_unref (menu);
	adw_header_bar_pack_end (ADW_HEADER_BAR (header), menu_btn);

	adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);

	GtkWidget *page = adw_preferences_page_new ();

	GtkWidget *group = adw_preferences_group_new ();
	adw_preferences_group_set_title (ADW_PREFERENCES_GROUP (group), "状态");

	a->row = ADW_ACTION_ROW (adw_action_row_new ());
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (a->row), "服务正常，待启动");
	a->sw = GTK_SWITCH (gtk_switch_new ());
	gtk_widget_set_valign (GTK_WIDGET (a->sw), GTK_ALIGN_CENTER);
	adw_action_row_add_suffix (a->row, GTK_WIDGET (a->sw));
	adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), GTK_WIDGET (a->row));

	adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), ADW_PREFERENCES_GROUP (group));

	GtkWidget *log_group = adw_preferences_group_new ();
	adw_preferences_group_set_title (ADW_PREFERENCES_GROUP (log_group), "日志");

	GtkWidget *scroll = gtk_scrolled_window_new ();
	gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
					GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_has_frame (GTK_SCROLLED_WINDOW (scroll), TRUE);
	gtk_widget_set_size_request (scroll, -1, 300);
	gtk_widget_set_vexpand (scroll, TRUE);

	a->log = GTK_TEXT_VIEW (gtk_text_view_new ());
	gtk_text_view_set_editable (a->log, FALSE);
	gtk_text_view_set_cursor_visible (a->log, FALSE);
	gtk_text_view_set_monospace (a->log, TRUE);
	gtk_text_view_set_wrap_mode (a->log, GTK_WRAP_NONE);
	gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (a->log));
	adw_preferences_group_add (ADW_PREFERENCES_GROUP (log_group), scroll);

	adw_preferences_page_add (ADW_PREFERENCES_PAGE (page), ADW_PREFERENCES_GROUP (log_group));
	a->log_group = log_group;
	gtk_widget_set_visible (log_group, a->show_log);

	adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), page);


	adw_application_window_set_content (a->window, toolbar);

	g_signal_connect (a->sw, "notify::active", G_CALLBACK (on_switch), a);
	g_signal_connect (a->window, "close-request", G_CALLBACK (on_close_request), a);

	a->poll_id = g_timeout_add (a->interval_ms, poll_state, a);
	poll_state (a);

	if (a->auto_start) {
		char buf[64];
		service_cmd ("on\n", buf, sizeof buf);
	}

	if (a->check_on_start)
		on_check (NULL, a);

	gtk_window_present (GTK_WINDOW (a->window));
}

int
main (int argc, char **argv)
{
	state = g_new0 (App, 1);
	state->app = adw_application_new ("org.leleya.steamipv6", G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect (state->app, "activate", G_CALLBACK (on_activate), NULL);

	int status = g_application_run (G_APPLICATION (state->app), argc, argv);

	g_clear_object (&state->app);
	g_free (state);
	return status;
}
