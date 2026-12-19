/**
 * \file
 * Copyright 2018 Microsoft
 * Licensed under the MIT license. See LICENSE file in the project root for full license information.
 */
#ifndef __MONO_METADATA_CLASS_INIT_H__
#define __MONO_METADATA_CLASS_INIT_H__

#include <glib.h>
#include <mono/metadata/metadata.h>
#include <mono/metadata/class-internals.h>

MONO_COMPONENT_API gboolean
mono_class_init_internal (MonoClass *klass);

void
mono_classes_init (void);

MonoClass *
mono_class_create_from_typedef (MonoImage *image, guint32 type_token, MonoError *error);

MonoClass*
mono_class_create_generic_inst (MonoGenericClass *gclass);

MonoClass *
mono_class_create_bounded_array (MonoClass *element_class, uint32_t rank, mono_bool bounded);

MONO_COMPONENT_API MonoClass *
mono_class_create_array (MonoClass *element_class, uint32_t rank);

MONO_COMPONENT_API MonoClass *
mono_class_create_generic_parameter (MonoGenericParam *param);

MonoClass *
mono_class_create_ptr (MonoType *type);

MonoClass *
mono_class_create_fnptr (MonoMethodSignature *sig);

void
mono_class_setup_vtable_general (MonoClass *klass, MonoMethod **overrides, int onum, GList *in_setup);

void
mono_class_init_sizes (MonoClass *klass);

void
mono_class_setup_basic_field_info (MonoClass *klass);

void
mono_class_setup_fields (MonoClass *klass);

MONO_COMPONENT_API void
mono_class_setup_methods (MonoClass *klass);

void
mono_class_setup_properties (MonoClass *klass);

void
mono_class_setup_events (MonoClass *klass);

void
mono_class_layout_fields (MonoClass *klass, int base_instance_size, int packing_size, int real_size, gboolean sre);

void
mono_class_setup_interface_offsets (MonoClass *klass);

MONO_COMPONENT_API void
mono_class_setup_vtable (MonoClass *klass);

/* plan2x S3 (MONO_WASM_JIT_S3): class-hierarchy analysis records, class-setup-vtable.c. */
gboolean
mono_class_cha_enabled (void);
gint32 *
mono_class_cha_word (MonoMethod *m);
void
mono_class_cha_stats (gint32 *records, gint32 *marked);
gint32 *
mono_class_cha_word_for_guard (MonoMethod *m);
gint32
mono_class_cha_late_flips (void);
gint32 *
mono_class_cha_dep_word_new (void);
void
mono_class_cha_dep_register (MonoMethod *m, gint32 *w);
gint32
mono_class_cha_dep_retired (void);
gint32
mono_class_cha_dep_links (void);

extern int (*mono_class_cha_compiling_probe) (void);
extern void (*mono_class_cha_flip_hook) (MonoClass *klass, int ndeps);

gint32
mono_class_cha_late_flips_compiling (void);
int
mono_class_cha_shared (gint32 *rotations);
int
mono_class_cha_rta_on (void);
void
mono_class_cha_rta_note (MonoClass *klass);
int
mono_class_cha_rta_state (MonoMethod *m, MonoClass **by);
void
mono_class_cha_rta_census (gint32 *classes, gint32 *marks, gint32 *skipped, gint32 *set, gint32 *set_rta, gint32 *set_guarded, gint32 *set_guarded_clear);

int
mono_class_cha_dense (void);

void
mono_class_setup_parent    (MonoClass *klass, MonoClass *parent);

void
mono_class_setup_mono_type (MonoClass *klass);

void
mono_class_setup_has_finalizer (MonoClass *klass);

void
mono_class_setup_nested_types (MonoClass *klass);

MonoClass *
mono_class_create_array_fill_type (void);

void
mono_class_set_runtime_vtable (MonoClass *klass, MonoVTable *vtable);

#endif
