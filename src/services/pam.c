/* libgnomesu - Library for providing superuser privileges to GNOME apps.
 * Copyright (C) 2003,2004,2005  Hongli Lai
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the
 * Free Software Foundation, Inc., 59 Temple Place - Suite 330,
 * Boston, MA 02111-1307, USA.
 */

#ifndef _PAM_C_
#define _PAM_C_

#ifdef HAVE_PAM

#include <gtk/gtk.h>
#include <gdk/gdk.h>
#include <gdk/gdkx.h>
#include <glib-unix.h>

#include <libintl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <pwd.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <signal.h>

#include "pam.h"
#include "utils.h"
#include "libgnomesu.h"
#include "prefix.h"
#include "gnomesu-auth-dialog.h"

G_BEGIN_DECLS


#undef _
#define _(x) dgettext (GETTEXT_PACKAGE, x)


/* Show an error message */
static void
bomb (GnomesuAuthDialog *auth, gchar *format, ...)
{
	GtkWidget *dialog;
	va_list ap;
	gchar *msg;

	va_start (ap, format);
	msg = g_strdup_vprintf (format, ap);
	va_end (ap);

	dialog = gtk_message_dialog_new ((GtkWindow *) auth,
		GTK_DIALOG_MODAL,
		GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
		"%s", msg);
	gtk_window_set_resizable (GTK_WINDOW (dialog), FALSE);
	gtk_dialog_run (GTK_DIALOG (dialog));
	gtk_widget_destroy (dialog);
}


static gboolean
detect (const gchar *exe, const gchar *user)
{
	struct stat buf;
	gchar *filename;

	if (g_getenv ("GNOMESU_DISABLE_PAM")
	    && strcmp (g_getenv ("GNOMESU_DISABLE_PAM"), "1") == 0)
		return FALSE;

	/* Check whether gnomesu-pam-backend is present and setuid root */
	filename = g_strdup_printf ("%s/gnomesu-pam-backend", LIBEXECDIR);
	if (stat (filename, &buf) == -1) {
		g_free (filename);
		return FALSE;
	} else {
		g_free (filename);
		return (buf.st_uid == 0) && (buf.st_mode & S_ISUID);
	}
}


/* Bytes received from the backend that are not yet a whole line */
typedef struct {
	int fd;
	gsize len;
	char data[1024];
} LineReader;


static gboolean
fd_ready_cb (gint fd, GIOCondition condition, gpointer data)
{
	*(gboolean *) data = TRUE;
	return G_SOURCE_REMOVE;
}


/* Read one line, including its newline, while keeping the GUI running.
   Returns FALSE on end of file, error, overlong line or *cancelled. */
static gboolean
read_line (LineReader *reader, char *line, gsize size, const gboolean *cancelled)
{
	for (;;) {
		char *newline;
		gboolean ready = FALSE;
		guint source;
		ssize_t n;

		newline = memchr (reader->data, '\n', reader->len);
		if (newline) {
			gsize line_len = newline - reader->data + 1;

			if (line_len >= size)
				return FALSE;
			memcpy (line, reader->data, line_len);
			line[line_len] = '\0';
			reader->len -= line_len;
			memmove (reader->data, newline + 1, reader->len);
			return TRUE;
		}
		if (reader->len == sizeof (reader->data))
			return FALSE;

		source = g_unix_fd_add (reader->fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
			fd_ready_cb, &ready);
		while (!ready && !*cancelled)
			gtk_main_iteration ();
		if (!ready)
			g_source_remove (source);
		if (*cancelled)
			return FALSE;

		n = read (reader->fd, reader->data + reader->len,
			sizeof (reader->data) - reader->len);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			return FALSE;
		reader->len += n;
	}
}


static void
info_response_cb (GtkDialog *dialog, gint response_id, gpointer cancelled)
{
	*(gboolean *) cancelled = TRUE;
}


/* A window showing a message from PAM, such as "touch your security key" */
static GtkWidget *
info_window_new (const gchar *title, const gchar **argv, gboolean show_command,
	gboolean *cancelled)
{
	GtkWidget *window;

	window = gtk_message_dialog_new (NULL, 0, GTK_MESSAGE_INFO,
		GTK_BUTTONS_CANCEL, "%s", "");
	gtk_window_set_title (GTK_WINDOW (window),
		title ? title : _("Authentication Required"));
	gtk_window_set_position (GTK_WINDOW (window), GTK_WIN_POS_CENTER);
	gtk_window_set_keep_above (GTK_WINDOW (window), TRUE);
	gtk_window_set_resizable (GTK_WINDOW (window), FALSE);
	gtk_window_set_icon_name (GTK_WINDOW (window), "dialog-password");

	if (show_command) {
		gchar *command = LGSD(create_command) (argv);

		gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (window),
			"%s", command);
		g_free (command);
	}

	g_signal_connect (window, "response",
		G_CALLBACK (info_response_cb), cancelled);
	/* Keep the widget alive; spawn_async2 destroys it */
	g_signal_connect (window, "delete-event", G_CALLBACK (gtk_true), NULL);
	return window;
}


static gboolean
spawn_async2 (const gchar *user, const gchar **argv, GPid *pid,
	GdkPixbuf *icon, const gchar *title, gboolean show_command)
{
	int mypid, parent_pipe[2], child_pipe[2];

	g_return_val_if_fail (argv != NULL, FALSE);

	if (!user)
		user = "root";

	if (pipe (parent_pipe) == -1)
		return FALSE;
	if (pipe (child_pipe) == -1) {
		close (parent_pipe[0]);
		close (parent_pipe[1]);
		return FALSE;
	}


	mypid = fork ();
	switch (mypid) {
	case -1: /* error */
		close (parent_pipe[0]);
		close (parent_pipe[1]);
		close (child_pipe[0]);
		close (child_pipe[1]);
		return FALSE;

	case 0: /* child */
	    {
		GList *args = NULL;
		gchar **su_argv;

		close (child_pipe[1]);
		close (parent_pipe[0]);

		glt_add ( args, strf ("%s/gnomesu-pam-backend", LIBEXECDIR) );
		glt_add ( args, strf ("%d", child_pipe[0]) );
		glt_add ( args, strf ("%d", parent_pipe[1]) );
		glt_add ( args, user );
		glt_addv (args, argv);
		su_argv = glt_to_vector (args, NULL);

		putenv ("_GNOMESU_PAM_BACKEND_START=1");
		/* Cancel relies on SIGTERM; do not inherit an ignored one */
		signal (SIGTERM, SIG_DFL);
		execv (su_argv[0], su_argv);
		_exit (1);
		break;
	    }

	default: /* parent */
	    {
		gchar buf[1024];
		LineReader reader = { 0 };
		int status;
		GnomesuAuthDialog *gui = NULL;
		GtkWidget *info = NULL;
		gboolean cancelled = FALSE;
		guint tries = 0;

		close (parent_pipe[1]);
		close (child_pipe[0]);
		reader.fd = parent_pipe[0];

		while (read_line (&reader, buf, sizeof (buf), &cancelled)) {
			if (cmp (buf, "DONE\n")) {
				if (info)
					gtk_widget_destroy (info);
				if (gui)
					gtk_widget_destroy (GTK_WIDGET (gui));
				while (gtk_events_pending ())
					gtk_main_iteration ();
				close (parent_pipe[0]);
				close (child_pipe[1]);
				if (pid)
					*pid = mypid;
				return TRUE;

			} else if (g_str_has_prefix (buf, "INFO ")) {
				gchar *text;

				g_strchomp (buf);
				text = g_strcompress (buf + strlen ("INFO "));
				if (gui)
					gtk_widget_hide (GTK_WIDGET (gui));
				if (!info)
					info = info_window_new (title, argv,
						show_command, &cancelled);
				/* Plain text: the message is not interpreted as markup */
				g_object_set (info, "text", text, NULL);
				gtk_widget_show_all (info);
				gtk_window_present (GTK_WINDOW (info));
				g_free (text);

			} else if (cmp (buf, "INCORRECT_PASSWORD\n")) {
				tries++;
				if (!gui)
					continue;
				if (tries >= 2)
					gnomesu_auth_dialog_set_mode (gui, GNOMESU_MODE_LAST_CHANCE);
				else
					gnomesu_auth_dialog_set_mode (gui, GNOMESU_MODE_WRONG_PASSWORD);

			} else if (cmp (buf, "ASK_PASS\n") ||
				   g_str_has_prefix (buf, "ASK_SECRET ")) {
				gchar *password = NULL;
				gchar *tmp;

				if (info) {
					gtk_widget_destroy (info);
					info = NULL;
				}

				if (!gui) {
					/* Create GUI if not already done */
					gui = (GnomesuAuthDialog *) gnomesu_auth_dialog_new ();

					if (show_command) {
						tmp = LGSD(create_command) (argv);
						gnomesu_auth_dialog_set_command (gui, tmp);
						g_free (tmp);
					}
					if (title)
						gtk_window_set_title (GTK_WINDOW (gui), title);
					if (icon)
						gnomesu_auth_dialog_set_icon (gui, icon);
				} else {
					/* Still insensitive from the previous answer */
					gnomesu_auth_dialog_set_mode (gui, GNOMESU_MODE_NORMAL);
				}

				/* Set the texts every time: a PIN and a password
				   may both be asked for. */
				if (g_str_has_prefix (buf, "ASK_SECRET ")) {
					gchar *prompt;

					g_strchomp (buf);
					prompt = g_strcompress (buf + strlen ("ASK_SECRET "));
					gnomesu_auth_dialog_set_desc_ps (gui,
						_("The requested action needs further authentication."),
						prompt);
					gnomesu_auth_dialog_set_prompt (gui, _("PIN:"));
					g_free (prompt);
				} else if (!cmp (user, "root")) {
					tmp = strf (_("Please enter %s's password and click Continue."), user);
					gnomesu_auth_dialog_set_desc_ps (gui,
						_("The requested action needs further authentication."), tmp);
					g_free (tmp);

					tmp = g_strdup_printf (_("%s's _password:"), user);
					gnomesu_auth_dialog_set_prompt (gui, tmp);
					g_free (tmp);
				} else {
					gnomesu_auth_dialog_set_desc (gui, NULL);
					gnomesu_auth_dialog_set_prompt (gui, NULL);
				}

				password = gnomesu_auth_dialog_prompt (gui);
				if (!password) {
					cancelled = TRUE;
					break;
				}

				write (child_pipe[1], password, strlen (password));
				gnomesu_free_password (&password);
				write (child_pipe[1], "\n", 1);

			/* These are all errors */
			} else if (cmp (buf, "PASSWORD_FAIL\n")) {
				break;

			} else if (cmp (buf, "NO_SUCH_USER\n")) {
				bomb (gui, _("User '%s' doesn't exist."),
					user);
				break;

			} else if (cmp (buf, "ERROR\n")) {
				bomb (gui, _("An unknown error occured while authenticating."));
				break;

			} else if (cmp (buf, "DENIED\n")) {
				bomb (gui, _("You do not have permission to authenticate."));
				break;

			} else if (cmp (buf, "AUTHINFO_UNAVAIL\n")) {
				bomb (gui, _("Unable to access the authentication information."));
				break;

			} else if (cmp (buf, "MAXTRIES\n")) {
				bomb (gui, _("You reached the limit of tries to authenticate."));
				break;

			} else if (cmp (buf, "USER_EXPIRED\n")) {
				bomb (gui, _("User account '%s' has expired."),
					user);
				break;

			} else if (cmp (buf, "PASSWORD_EXPIRED\n")) {
				bomb (gui, _("The password of '%s' has expired. Please update the password."),
					user);
				break;

			} else if (cmp (buf, "INIT_ERROR\n")) {
				bomb (gui, _("Unable to initialize the PAM authentication system."));
				break;

			} else {
				/* Unknown line: the backend may still be waiting */
				cancelled = TRUE;
				break;
			}
		}

		/* It may be waiting for a security key touch, which closing
		   the pipe would not interrupt. */
		if (cancelled)
			kill (mypid, SIGTERM);

		if (info)
			gtk_widget_destroy (info);
		if (gui)
			gtk_widget_destroy (GTK_WIDGET (gui));
		while (gtk_events_pending ())
			gtk_main_iteration ();

		close (parent_pipe[0]);
		close (child_pipe[1]);

		while (waitpid (mypid, &status, WNOHANG) == 0) {
			while (gtk_events_pending ())
				gtk_main_iteration ();
			usleep (100000);
		}

		return FALSE;
	    }
	}

	return FALSE;
}


GnomeSuService *
__gnomesu_pam_service_new (void)
{
	GnomeSuService *service;

	service = (GnomeSuService *) g_new0 (GnomeSuService, 1);
	service->detect = detect;
	service->spawn_async2 = spawn_async2;
	return service;
}


G_END_DECLS

#endif /* HAVE_PAM */

#endif /* _PAM_C_ */
