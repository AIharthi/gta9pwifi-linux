#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#include <stdlib.h>

static double g_alpha = 0.0;

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)widget;
    (void)data;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, g_alpha);
    cairo_paint(cr);
    return FALSE;
}

static void on_realize(GtkWidget *widget, gpointer data) {
    (void)data;
    GdkWindow *win = gtk_widget_get_window(widget);
    if (win) {
        cairo_region_t *empty = cairo_region_create();
        gdk_window_input_shape_combine_region(win, empty, 0, 0);
        cairo_region_destroy(empty);
    }
}

int main(int argc, char **argv) {
    if (argc >= 2) {
        g_alpha = atof(argv[1]);
        if (g_alpha < 0.0) g_alpha = 0.0;
        if (g_alpha > 0.85) g_alpha = 0.85;
    }

    gtk_init(&argc, &argv);

    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_widget_set_app_paintable(win, TRUE);

    GdkScreen *screen = gtk_widget_get_screen(win);
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (visual) {
        gtk_widget_set_visual(win, visual);
    }

    gtk_layer_init_for_window(GTK_WINDOW(win));
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_namespace(GTK_WINDOW(win), "gta9p-dimmer");

    g_signal_connect(win, "draw", G_CALLBACK(on_draw), NULL);
    g_signal_connect(win, "realize", G_CALLBACK(on_realize), NULL);

    gtk_widget_show_all(win);
    gtk_main();
    return 0;
}
