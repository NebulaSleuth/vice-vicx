/** \file   settings_u64turbo.c
 * \brief  Settings widget for the Ultimate's turbo
 */

/*
 * $VICERES U64TurboControl     x64sc
 * $VICERES U64CPUSpeed         x64sc
 * $VICERES U64BadlineTiming    x64sc
 * $VICERES U64SCPUDetect       x64sc
 */

/*
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"
#include <gtk/gtk.h>

#include "vice_gtk3.h"

#include "settings_u64turbo.h"


/** \brief  "Turbo Control" as in the Ultimate's menu */
static const vice_gtk3_combo_entry_int_t control_modes[] = {
    { "Off",                 0 },
    { "Manual",              1 },
    { "U64 Turbo Registers", 2 },
    { "TurboEnable Bit",     3 },
    VICE_GTK3_COMBO_ENTRY_INT_LIST_END
};

/** \brief  "CPU Speed" as in the menu of a U64-II / C64 Ultimate */
static const vice_gtk3_combo_entry_int_t cpu_speeds[] = {
    { " 1 MHz",  1 },
    { " 2 MHz",  2 },
    { " 3 MHz",  3 },
    { " 4 MHz",  4 },
    { " 6 MHz",  6 },
    { " 8 MHz",  8 },
    { "10 MHz", 10 },
    { "12 MHz", 12 },
    { "14 MHz", 14 },
    { "16 MHz", 16 },
    { "20 MHz", 20 },
    { "24 MHz", 24 },
    { "32 MHz", 32 },
    { "40 MHz", 40 },
    { "48 MHz", 48 },
    { "64 MHz", 64 },
    VICE_GTK3_COMBO_ENTRY_INT_LIST_END
};


/** \brief  Create a left-aligned label
 *
 * \param[in]   text    label text
 *
 * \return  GtkLabel
 */
static GtkWidget *create_label(const char *text)
{
    GtkWidget *label = gtk_label_new(text);

    gtk_widget_set_halign(label, GTK_ALIGN_START);
    return label;
}

/** \brief  Create widget to control the Ultimate's turbo
 *
 * \param[in]   parent  parent widget (unused)
 *
 * \return  GtkGrid
 */
GtkWidget *settings_u64turbo_widget_create(GtkWidget *parent)
{
    GtkWidget *grid;
    GtkWidget *widget;

    grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);

    gtk_grid_attach(GTK_GRID(grid), create_label("Turbo Control"), 0, 0, 1, 1);
    widget = vice_gtk3_resource_combo_int_new("U64TurboControl", control_modes);
    gtk_grid_attach(GTK_GRID(grid), widget, 1, 0, 1, 1);

    gtk_grid_attach(GTK_GRID(grid), create_label("CPU Speed"), 0, 1, 1, 1);
    widget = vice_gtk3_resource_combo_int_new("U64CPUSpeed", cpu_speeds);
    gtk_grid_attach(GTK_GRID(grid), widget, 1, 1, 1, 1);

    widget = vice_gtk3_resource_check_button_new("U64BadlineTiming",
                                                 "Badline Timing (the CPU waits on badlines)");
    gtk_grid_attach(GTK_GRID(grid), widget, 0, 2, 2, 1);

    widget = vice_gtk3_resource_check_button_new("U64SCPUDetect",
                                                 "SuperCPU Detect (D0BC)");
    gtk_grid_attach(GTK_GRID(grid), widget, 0, 3, 2, 1);

    gtk_widget_show_all(grid);
    return grid;
}
