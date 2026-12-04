// SPDX-FileCopyrightText: 2024-2025 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gtk/gtk.h>
#include "gtkhelper.h"
#include "window-iface.h"
#include "window-modal.h"

static void modal_cleanup(struct modal_data *modal_data) {
  struct alsa_card *card = modal_data->card;

  if (modal_data->phase == MODAL_FAILED && modal_data->parent_label)
    gtk_label_set_text(
      GTK_LABEL(modal_data->parent_label),
      "Update failed. Please close the window and retry."
    );

  g_clear_handle_id(&modal_data->timeout_id, g_source_remove);
  if (card->serial &&
      (modal_data->phase == MODAL_WAITING_FOR_REBOOT ||
       modal_data->phase == MODAL_REBOOT_TIMED_OUT))
    alsa_unregister_reopen_callback(card->serial);

  if (card->window_modal == modal_data->dialog)
    card->window_modal = NULL;
}

static void modal_no_callback(GtkWidget *w, struct modal_data *modal_data) {
  modal_cleanup(modal_data);
  gtk_window_destroy(GTK_WINDOW(modal_data->dialog));
  check_modal_window_closed();
}

static void modal_yes_callback(GtkWidget *w, struct modal_data *modal_data) {
  modal_data->phase = MODAL_RUNNING;

  // remove the buttons
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child(modal_data->button_box)))
    gtk_box_remove(GTK_BOX(modal_data->button_box), child);

  // add a progress bar
  modal_data->progress_bar = gtk_progress_bar_new();
  gtk_box_append(GTK_BOX(modal_data->button_box), modal_data->progress_bar);

  // change the title
  gtk_window_set_title(
    GTK_WINDOW(modal_data->dialog), modal_data->title_active
  );

  modal_data->callback(modal_data);
}

static gboolean modal_is_busy(struct modal_data *modal_data) {
  return modal_data->phase == MODAL_RUNNING ||
         modal_data->phase == MODAL_WAITING_FOR_REBOOT;
}

// Handle window close (X button)
static gboolean modal_close_request(
  GtkWindow         *window,
  struct modal_data *modal_data
) {
  if (!modal_is_busy(modal_data))
    modal_no_callback(NULL, modal_data);
  return TRUE;
}

// Handle Escape key
static gboolean modal_key_pressed(
  GtkEventControllerKey *controller,
  guint                  keyval,
  guint                  keycode,
  GdkModifierType        state,
  struct modal_data     *modal_data
) {
  if (keyval == GDK_KEY_Escape && !modal_is_busy(modal_data)) {
    modal_no_callback(NULL, modal_data);
    return TRUE;
  }
  return FALSE;
}

static void free_modal_data(gpointer user_data) {
  struct modal_data *modal_data = user_data;

  if (modal_data->parent_label)
    g_object_remove_weak_pointer(
      G_OBJECT(modal_data->parent_label), (gpointer *)&modal_data->parent_label
    );
  alsa_card_unref(modal_data->card);
  g_free(modal_data);
}

void detach_card_modal(struct alsa_card *card) {
  GtkWidget *dialog = card->window_modal;
  if (!dialog)
    return;

  struct modal_data *modal_data = g_object_get_data(
    G_OBJECT(dialog), "modal_data"
  );
  card->window_modal = NULL;
  if (modal_data->phase == MODAL_CONFIRMING)
    gtk_window_destroy(GTK_WINDOW(dialog));
  else
    gtk_window_set_transient_for(GTK_WINDOW(dialog), NULL);
}

void create_modal_window(
  GtkWidget        *w,
  struct alsa_card *card,
  const char       *title,
  const char       *title_active,
  const char       *message,
  modal_callback    callback
) {
  if (card->window_modal) {
    fprintf(stderr, "Error: Modal window already open\n");
    return;
  }

  GtkWidget *dialog = gtk_window_new();

  struct modal_data *modal_data = g_new0(struct modal_data, 1);
  modal_data->card = alsa_card_ref(card);
  modal_data->title_active = title_active;
  modal_data->dialog = dialog;
  modal_data->callback = callback;
  modal_data->phase = MODAL_CONFIRMING;

  gtk_window_set_title(GTK_WINDOW(dialog), title);
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  if (card->window_main)
    gtk_window_set_transient_for(
      GTK_WINDOW(dialog), GTK_WINDOW(card->window_main)
    );
  gtk_widget_add_css_class(dialog, "window-frame");
  gtk_widget_add_css_class(dialog, "modal");

  GtkWidget *content_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 50);
  gtk_window_set_child(GTK_WINDOW(dialog), content_box);
  gtk_widget_add_css_class(content_box, "window-content");
  gtk_widget_add_css_class(content_box, "top-level-content");
  gtk_widget_add_css_class(content_box, "big-padding");

  modal_data->label = gtk_label_new(message);
  gtk_box_append(GTK_BOX(content_box), modal_data->label);

  GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_margin(sep, 0);
  gtk_box_append(GTK_BOX(content_box), sep);

  modal_data->button_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 50);
  gtk_widget_set_halign(modal_data->button_box, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(content_box), modal_data->button_box);

  g_object_set_data_full(
    G_OBJECT(dialog), "modal_data", modal_data, free_modal_data
  );

  // Handle window close (X button)
  g_signal_connect(
    dialog, "close-request", G_CALLBACK(modal_close_request), modal_data
  );

  // Handle Escape key
  GtkEventController *key_controller = gtk_event_controller_key_new();
  g_signal_connect(
    key_controller, "key-pressed", G_CALLBACK(modal_key_pressed), modal_data
  );
  gtk_widget_add_controller(dialog, key_controller);

  GtkWidget *no_button = gtk_button_new_with_label("No");
  g_signal_connect(
    no_button, "clicked", G_CALLBACK(modal_no_callback), modal_data
  );
  gtk_box_append(GTK_BOX(modal_data->button_box), no_button);

  GtkWidget *yes_button = gtk_button_new_with_label("Yes");
  g_signal_connect(
    yes_button, "clicked", G_CALLBACK(modal_yes_callback), modal_data
  );
  gtk_box_append(GTK_BOX(modal_data->button_box), yes_button);

  card->window_modal = dialog;
  gtk_widget_set_visible(dialog, TRUE);
}

void create_modal_window_autostart(
  GtkWidget        *w,
  struct alsa_card *card,
  const char       *title,
  const char       *title_active,
  const char       *message,
  modal_callback    callback,
  GtkWidget        *parent_label
) {
  if (card->window_modal) {
    fprintf(stderr, "Error: Modal window already open\n");
    return;
  }

  GtkWidget *dialog = gtk_window_new();

  struct modal_data *modal_data = g_new0(struct modal_data, 1);
  modal_data->card = alsa_card_ref(card);
  modal_data->title_active = title_active;
  modal_data->dialog = dialog;
  modal_data->callback = callback;
  modal_data->parent_label = parent_label;
  modal_data->phase = MODAL_RUNNING;
  if (parent_label)
    g_object_add_weak_pointer(
      G_OBJECT(parent_label), (gpointer *)&modal_data->parent_label
    );

  gtk_window_set_title(GTK_WINDOW(dialog), title_active);
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  if (card->window_main)
    gtk_window_set_transient_for(
      GTK_WINDOW(dialog), GTK_WINDOW(card->window_main)
    );
  gtk_widget_add_css_class(dialog, "window-frame");
  gtk_widget_add_css_class(dialog, "modal");

  GtkWidget *content_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 50);
  gtk_window_set_child(GTK_WINDOW(dialog), content_box);
  gtk_widget_add_css_class(content_box, "window-content");
  gtk_widget_add_css_class(content_box, "top-level-content");
  gtk_widget_add_css_class(content_box, "big-padding");

  modal_data->label = gtk_label_new(message);
  gtk_box_append(GTK_BOX(content_box), modal_data->label);

  GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_margin(sep, 0);
  gtk_box_append(GTK_BOX(content_box), sep);

  modal_data->button_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 50);
  gtk_widget_set_halign(modal_data->button_box, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(content_box), modal_data->button_box);

  g_object_set_data_full(
    G_OBJECT(dialog), "modal_data", modal_data, free_modal_data
  );

  // Block window close (X button) during operation
  g_signal_connect(
    dialog, "close-request", G_CALLBACK(modal_close_request), modal_data
  );

  // Add progress bar directly (no Yes/No buttons)
  modal_data->progress_bar = gtk_progress_bar_new();
  gtk_box_append(GTK_BOX(modal_data->button_box), modal_data->progress_bar);

  card->window_modal = dialog;
  gtk_widget_set_visible(dialog, TRUE);

  // Start the callback
  callback(modal_data);
}

static void modal_show_result(
  struct modal_data *modal_data, enum modal_phase phase, const char *message
) {
  modal_data->phase = phase;

  GtkWidget *child;
  while ((child = gtk_widget_get_first_child(modal_data->button_box)))
    gtk_box_remove(GTK_BOX(modal_data->button_box), child);
  modal_data->progress_bar = NULL;

  GtkWidget *ok_button = gtk_button_new_with_label("Ok");
  g_signal_connect(
    ok_button, "clicked", G_CALLBACK(modal_no_callback), modal_data
  );
  gtk_box_append(GTK_BOX(modal_data->button_box), ok_button);

  if (message)
    gtk_label_set_text(GTK_LABEL(modal_data->label), message);
}

gboolean modal_update_progress(gpointer user_data) {
  struct progress_data *progress_data = user_data;
  struct modal_data *modal_data = progress_data->modal_data;

  if (modal_data->phase == MODAL_RUNNING) {
    if (progress_data->progress < 0) {
      modal_show_result(modal_data, MODAL_FAILED, progress_data->text);
    } else {
      gtk_progress_bar_set_fraction(
        GTK_PROGRESS_BAR(modal_data->progress_bar),
        progress_data->progress / 100.0
      );
      if (progress_data->text)
        gtk_label_set_text(GTK_LABEL(modal_data->label), progress_data->text);
    }
  }

  g_free(progress_data->text);
  g_free(progress_data);
  return G_SOURCE_REMOVE;
}

// make the progress bar move along
// if it gets to the end twice, something probably went wrong
static gboolean update_progress_bar_reboot(gpointer user_data) {
  struct modal_data *modal_data = user_data;

  if (modal_data->reboot_ticks >= 200) {
    modal_data->timeout_id = 0;
    modal_show_result(
      modal_data, MODAL_REBOOT_TIMED_OUT,
      "Reboot failed? Try unplugging/replugging/power-cycling the device."
    );
    return G_SOURCE_REMOVE;
  }

  modal_data->reboot_ticks++;
  gtk_progress_bar_set_fraction(
    GTK_PROGRESS_BAR(modal_data->progress_bar),
    (modal_data->reboot_ticks % 100) / 100.0
  );

  return G_SOURCE_CONTINUE;
}

// this is called when the card is seen again so we can close the
// modal window
static void modal_reopen_callback(void *user_data) {
  struct modal_data *modal_data = user_data;

  modal_cleanup(modal_data);
  gtk_window_destroy(GTK_WINDOW(modal_data->dialog));
}

// make a progress bar that moves while the device is rebooting
gboolean modal_start_reboot_progress(gpointer user_data) {
  struct modal_data *modal_data = user_data;

  if (modal_data->phase != MODAL_RUNNING)
    return G_SOURCE_REMOVE;

  modal_data->phase = MODAL_WAITING_FOR_REBOOT;
  gtk_label_set_text(GTK_LABEL(modal_data->label), "Rebooting...");

  modal_data->timeout_id = g_timeout_add(
    75, update_progress_bar_reboot, modal_data
  );

  if (modal_data->card->serial)
    alsa_register_reopen_callback(
      modal_data->card->serial, modal_reopen_callback, modal_data
    );

  return G_SOURCE_REMOVE;
}
