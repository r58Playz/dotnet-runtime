/**
 * \file
 * llvmonly runtime support code.
 *
 */

#include <config.h>
#include <mono/metadata/tokentype.h>
#include "llvmonly-runtime.h"
#include "aot-runtime.h"
#include <mono/utils/mono-conc-hashtable.h>

/*
 * SYNCHRONIZED_INNER wrappers are dummy stubs whose IL just throws
 * ExecutionEngineException ("Shouldn't be called."). The runtime is expected
 * to substitute the wrapped method during method-pointer resolution
 * (mini-runtime.c handles this inside mono_jit_compile_method_with_opt).
 *
 * mono_compile_method_checked does the substitution before AOT lookup, but
 * if AOT lookup fails (e.g. profile-only AOT where the wrapped method isn't
 * compiled), it returns NULL and the caller falls back to creating an interp
 * pointer. That fallback uses the original SYNCHRONIZED_INNER wrapper, which
 * would interp the dummy stub and throw at runtime.
 *
 * Apply the same unwrap before the interp fallback so we end up interpreting
 * the wrapped method's real IL. Synchronization is preserved by the
 * out-of-line outer synchronized wrapper.
 */
static MonoMethod *
unwrap_synchronized_inner (MonoMethod *method, MonoError *error)
{
	if (method->wrapper_type != MONO_WRAPPER_OTHER)
		return method;
	WrapperInfo *info = mono_marshal_get_wrapper_info (method);
	if (!info || info->subtype != WRAPPER_SUBTYPE_SYNCHRONIZED_INNER)
		return method;
	MonoMethod *unwrapped = info->d.synchronized_inner.method;
	if (method->is_inflated) {
		MonoGenericContext *ctx = mono_method_get_context (method);
		unwrapped = mono_class_inflate_generic_method_checked (unwrapped, ctx, error);
		if (!is_ok (error))
			return method;
	}
	return unwrapped;
}

/*
 * mini_llvmonly_load_method:
 *
 *   Return the AOT-ed code METHOD, or an interpreter entry for it.
 *
 */
gpointer
mini_llvmonly_load_method (MonoMethod *method, gboolean caller_gsharedvt, gboolean need_unbox, gpointer *out_arg, MonoError *error)
{
	gpointer addr = mono_compile_method_checked (method, error);

	if (!is_ok (error)) {
		mono_error_cleanup (error);
		error_init_reuse (error);
	}

	if (addr) {
		return mini_llvmonly_add_method_wrappers (method, (gpointer)addr, caller_gsharedvt, need_unbox, out_arg);
	} else {
		method = unwrap_synchronized_inner (method, error);
		return_val_if_nok (error, NULL);

#ifdef HOST_WASM
		if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED) {
			addr = mini_get_interp_callbacks ()->create_method_pointer (method, TRUE, error);
			return_val_if_nok (error, NULL);
			if (addr) {
				*out_arg = NULL;
				return addr;
			}
		}
#endif

		MonoFtnDesc *desc = mini_get_interp_callbacks ()->create_method_pointer_llvmonly (method, need_unbox, error);
		return_val_if_nok (error, NULL);
		*out_arg = desc->arg;
		return desc->addr;
	}
}

/*
 * Same but returns an ftndesc which might be newly allocated.
 */
MonoFtnDesc*
mini_llvmonly_load_method_ftndesc (MonoMethod *method, gboolean caller_gsharedvt, gboolean need_unbox, MonoError *error)
{
	/* Cache the ftndesc for the common ldftn/ldvirtftn path (caller_gsharedvt=FALSE, need_unbox=FALSE — what
	 * mono_ldftn / ldvirtfn_internal use). Without this, every ldftn/ldvirtftn of an AOT-backed method minted
	 * a fresh MonoFtnDesc from the never-freed mem-manager mempool -> unbounded native leak. It only bites with
	 * the wasm-JIT on: the JIT dispatches virtual calls straight into AOT bodies, whose ldvirtftn lowers to
	 * mono_ldvirtfn -> mono_ldftn -> here — a route the interpreter never takes (MINT_JIT_CALL is gated on
	 * !is_virtual; virtual calls interpret their target, and MINT_LDVIRTFTN already caches on imethod->ftndesc).
	 * This brings the AOT path to parity. The ftndesc is a pure function of the method (addr = compiled body +
	 * wrappers, arg = rgctx, both stable per method), so caching is correct and gives stable function-pointer
	 * identity. Lock-free lookup (hot path = hits); the lock is taken only on the first miss per method. */
	MonoJitMemoryManager *jit_mm = NULL;
	gboolean cacheable = !caller_gsharedvt && !need_unbox;
	if (cacheable) {
		jit_mm = jit_mm_for_method (method);
		MonoFtnDesc *cached = (MonoFtnDesc*) mono_conc_hashtable_lookup (jit_mm->ftndesc_hash, method);
		if (cached)
			return cached;
	}

	gpointer addr = mono_compile_method_checked (method, error);
	return_val_if_nok (error, NULL);

	if (addr) {
		gpointer arg = NULL;
		addr = mini_llvmonly_add_method_wrappers (method, (gpointer)addr, caller_gsharedvt, need_unbox, &arg);
		MonoFtnDesc *ftndesc = mini_llvmonly_create_ftndesc (method, addr, arg);
		if (cacheable) {
			jit_mm_lock (jit_mm);
			MonoFtnDesc *other = (MonoFtnDesc*) mono_conc_hashtable_insert (jit_mm->ftndesc_hash, method, ftndesc);
			jit_mm_unlock (jit_mm);
			if (other)   /* lost the publish race: reuse the winner (our extra desc stays in the mempool, one-time & bounded) */
				ftndesc = other;
		}
		return ftndesc;
	} else {
		method = unwrap_synchronized_inner (method, error);
		return_val_if_nok (error, NULL);

#ifdef HOST_WASM
		if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED) {
			addr = mini_get_interp_callbacks ()->create_method_pointer (method, TRUE, error);
			return_val_if_nok (error, NULL);
			if (addr)
				return mini_llvmonly_create_ftndesc (method, addr, NULL);
		}
#endif

		MonoFtnDesc *ftndesc = mini_get_interp_callbacks ()->create_method_pointer_llvmonly (method, need_unbox, error);
		return_val_if_nok (error, NULL);
		return ftndesc;
	}
}

/*
 * Same as load_method, but for delegates.
 * See mini_llvmonly_get_delegate_arg ().
 */
gpointer
mini_llvmonly_load_method_delegate (MonoMethod *method, gboolean caller_gsharedvt, gboolean need_unbox, gpointer *out_arg, MonoError *error)
{
	gpointer addr = mono_compile_method_checked (method, error);
	return_val_if_nok (error, NULL);

	if (addr) {
		if (need_unbox)
			addr = mono_aot_get_unbox_trampoline (method, NULL);
		*out_arg = mini_llvmonly_get_delegate_arg (method, addr);
		return addr;
	} else {
		method = unwrap_synchronized_inner (method, error);
		return_val_if_nok (error, NULL);

#ifdef HOST_WASM
		if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED) {
			addr = mini_get_interp_callbacks ()->create_method_pointer (method, TRUE, error);
			return_val_if_nok (error, NULL);
			if (addr) {
				*out_arg = NULL;
				return addr;
			}
		}
#endif

		MonoFtnDesc *desc = mini_get_interp_callbacks ()->create_method_pointer_llvmonly (method, need_unbox, error);
		return_val_if_nok (error, NULL);

		g_assert (!caller_gsharedvt);
		*out_arg = desc->arg;
		return desc->addr;
	}
}

gpointer
mini_llvmonly_get_delegate_arg (MonoMethod *method, gpointer method_ptr)
{
	gpointer arg = NULL;

	if (mono_method_needs_static_rgctx_invoke (method, FALSE))
		arg = mini_method_get_rgctx (method);

	/*
	 * Avoid adding gsharedvt in wrappers since they might not exist if
	 * this delegate is called through a gsharedvt delegate invoke wrapper.
	 * Instead, encode that the method is gsharedvt in del->extra_arg,
	 * the CEE_MONO_CALLI_EXTRA_ARG implementation in the JIT depends on this.
	 */
	g_assert ((((gsize)arg) & 1) == 0);
	if (method->is_inflated && (mono_aot_get_method_flags ((guint8*)method_ptr) & MONO_AOT_METHOD_FLAG_GSHAREDVT_VARIABLE)) {
		arg = (gpointer)(((gsize)arg) | 1);
	}
	return arg;
}


/*
 * mini_llvmonly_create_ftndesc:
 *
 *   Create a function descriptor of the form <addr, arg>, which
 * represents a callee ADDR with ARG as the last argument.
 * This is used for:
 * - generic sharing (ARG is the rgctx)
 * - gsharedvt signature wrappers (ARG is a function descriptor)
 *
 */
MonoFtnDesc*
mini_llvmonly_create_ftndesc (MonoMethod *m, gpointer addr, gpointer arg)
{
	MonoFtnDesc *ftndesc;

	if (m->dynamic)
		ftndesc = mono_dyn_method_alloc0 (m, sizeof (MonoFtnDesc));
	else
		ftndesc = (MonoFtnDesc*)m_method_alloc0 (m, sizeof (MonoFtnDesc));
	ftndesc->addr = addr;
	ftndesc->arg = arg;
	ftndesc->method = m;

	return ftndesc;
}

/**
 * mini_llvmonly_add_method_wrappers:
 *
 *   Add unbox/gsharedvt wrappers around COMPILED_METHOD if needed. Return the wrapper address or COMPILED_METHOD
 * if no wrapper is needed. Set OUT_ARG to the rgctx/extra argument needed to be passed to the returned method.
 */
gpointer
mini_llvmonly_add_method_wrappers (MonoMethod *m, gpointer compiled_method, gboolean caller_gsharedvt, gboolean add_unbox_tramp, gpointer *out_arg)
{
	gpointer addr;
	gboolean callee_gsharedvt;

	*out_arg = NULL;

	if (m->wrapper_type == MONO_WRAPPER_MANAGED_TO_MANAGED) {
		WrapperInfo *info = mono_marshal_get_wrapper_info (m);

		/*
		 * generic array helpers.
		 * Have to replace the wrappers with the original generic instances.
		 */
		if (info && info->subtype == WRAPPER_SUBTYPE_GENERIC_ARRAY_HELPER) {
			m = info->d.generic_array_helper.method;
		}
	} else if (m->wrapper_type == MONO_WRAPPER_OTHER) {
		WrapperInfo *info = mono_marshal_get_wrapper_info (m);

		/* Same for synchronized inner wrappers */
		if (info && info->subtype == WRAPPER_SUBTYPE_SYNCHRONIZED_INNER) {
			m = info->d.synchronized_inner.method;
		}
	}

	addr = compiled_method;

	if (add_unbox_tramp) {
		/*
		 * The unbox trampolines call the method directly, so need to add
		 * an rgctx tramp before them.
		 */
		addr = mono_aot_get_unbox_trampoline (m, addr);
	}

	g_assert (mono_llvm_only);
	g_assert (out_arg);

	callee_gsharedvt = mono_aot_get_method_flags ((guint8*)compiled_method) & MONO_AOT_METHOD_FLAG_GSHAREDVT_VARIABLE;

	if (!caller_gsharedvt && callee_gsharedvt) {
		MonoMethodSignature *sig, *gsig;
		MonoJitInfo *ji;
		MonoMethod *jmethod;
		gpointer wrapper_addr;

		ji = mini_jit_info_table_find (mono_get_addr_from_ftnptr (compiled_method));
		g_assert (ji);
		jmethod = jinfo_get_method (ji);

		/* Here m is a generic instance, while ji->method is the gsharedvt method implementing it */

		/* Call from normal/gshared code to gsharedvt code with variable signature */
		sig = mono_method_signature_internal (m);
		gsig = mono_method_signature_internal (jmethod);

		wrapper_addr = mini_get_gsharedvt_wrapper (TRUE, addr, sig, gsig, -1, FALSE);

		/*
		 * This is a gsharedvt in wrapper, it gets passed a ftndesc for the gsharedvt method as an argument.
		 */
		*out_arg = mini_llvmonly_create_ftndesc (m, addr, mini_method_get_rgctx (m));
		addr = wrapper_addr;
		//printf ("IN: %s\n", mono_method_full_name (m, TRUE));
	}

	if (!(*out_arg) && mono_method_needs_static_rgctx_invoke (m, FALSE))
		*out_arg = mini_method_get_rgctx (m);

	if (caller_gsharedvt && !callee_gsharedvt) {
		/*
		 * The caller uses the gsharedvt calling convention, have to add an out wrapper.
		 */
		gpointer out_wrapper = mini_get_gsharedvt_wrapper (FALSE, NULL, mono_method_signature_internal (m), NULL, -1, FALSE);
		MonoFtnDesc *out_wrapper_arg = mini_llvmonly_create_ftndesc (m, addr, *out_arg);

		addr = out_wrapper;
		*out_arg = out_wrapper_arg;
	}

	return addr;
}

static inline MonoVTableEEData*
get_vtable_ee_data (MonoVTable *vtable)
{
	MonoVTableEEData *ee_data = (MonoVTableEEData*)vtable->ee_data;

	if (G_UNLIKELY (!ee_data)) {
		ee_data = m_class_alloc0 (vtable->klass, sizeof (MonoVTableEEData));
		mono_memory_barrier ();
		vtable->ee_data = ee_data;
	}
	return ee_data;
}

static void
alloc_gsharedvt_vtable (MonoVTable *vtable)
{
	MonoVTableEEData *ee_data = get_vtable_ee_data (vtable);

	if (!ee_data->gsharedvt_vtable) {
		gpointer *vt = (gpointer*)m_class_alloc0 (vtable->klass, (m_class_get_vtable_size (vtable->klass) + MONO_IMT_SIZE) * sizeof (gpointer));
		ee_data->gsharedvt_vtable = (MonoFtnDesc**)(vt + MONO_IMT_SIZE);
	}
}

typedef struct {
	MonoVTable *vtable;
	int slot;
} IMTTrampInfo;

typedef gpointer (*IMTTrampFunc) (gpointer *arg, MonoMethod *imt_method);

/*
 * mini_llvmonly_initial_imt_tramp:
 *
 *  This function is called the first time a call is made through an IMT trampoline.
 * It should have the same signature as the llvmonly_imt_tramp_... functions.
 */
static gpointer
mini_llvmonly_initial_imt_tramp (gpointer *arg, MonoMethod *imt_method)
{
	IMTTrampInfo *info = (IMTTrampInfo*)arg;
	IMTTrampFunc **imt;
	IMTTrampFunc *ftndesc;
	IMTTrampFunc func;

	mono_vtable_build_imt_slot (info->vtable, info->slot);

	imt = (IMTTrampFunc**)info->vtable;
	imt -= MONO_IMT_SIZE;

	/* Return what the real IMT trampoline returns */
	ftndesc = imt [info->slot];
	func = ftndesc [0];

	if (func == (IMTTrampFunc)mini_llvmonly_initial_imt_tramp)
		/* Happens when the imt slot contains only a generic virtual method */
		return NULL;
	return func ((gpointer *)ftndesc [1], imt_method);
}

/* This is called indirectly through an imt slot. */
static gpointer
llvmonly_imt_tramp (gpointer *arg, MonoMethod *imt_method)
{
	int i = 0;

	/* arg points to an array created in mini_llvmonly_get_imt_trampoline () */
	while (arg [i] && arg [i] != imt_method)
		i += 2;
	g_assert (arg [i]);

	return arg [i + 1];
}

/* Optimized versions of mini_llvmonly_imt_trampoline () for different table sizes */
static gpointer
llvmonly_imt_tramp_1 (gpointer *arg, MonoMethod *imt_method)
{
	//g_assert (arg [0] == imt_method);
	return arg [1];
}

static gpointer
llvmonly_imt_tramp_2 (gpointer *arg, MonoMethod *imt_method)
{
	//g_assert (arg [0] == imt_method || arg [2] == imt_method);
	if (arg [0] == imt_method)
		return arg [1];
	else
		return arg [3];
}

static gpointer
llvmonly_imt_tramp_3 (gpointer *arg, MonoMethod *imt_method)
{
	//g_assert (arg [0] == imt_method || arg [2] == imt_method || arg [4] == imt_method);
	if (arg [0] == imt_method)
		return arg [1];
	else if (arg [2] == imt_method)
		return arg [3];
	else
		return arg [5];
}

static gpointer
llvmonly_fallback_imt_tramp_1 (gpointer *arg, MonoMethod *imt_method)
{
	if (G_LIKELY (arg [0] == imt_method))
		return arg [1];
	else
		return NULL;
}

static gpointer
llvmonly_fallback_imt_tramp_2 (gpointer *arg, MonoMethod *imt_method)
{
	if (arg [0] == imt_method)
		return arg [1];
	else if (arg [2] == imt_method)
		return arg [3];
	else
		return NULL;
}

/*
 * A version of the imt trampoline used for generic virtual/variant iface methods.
 * Unlikely a normal imt trampoline, its possible that IMT_METHOD is not found
 * in the search table. The original JIT code had a 'fallback' trampoline it could
 * call, but we can't do that, so we just return NULL, and the compiled code
 * will handle it.
 */
static gpointer
llvmonly_fallback_imt_tramp (gpointer *arg, MonoMethod *imt_method)
{
	int i = 0;

	while (arg [i] && arg [i] != imt_method)
		i += 2;
	if (!arg [i])
		return NULL;

	return arg [i + 1];
}

gpointer
mini_llvmonly_get_imt_trampoline (MonoVTable *vtable, MonoIMTCheckItem **imt_entries, int count, gpointer fail_tramp)
{
	gpointer *buf;
	gpointer *res;
	int i, index, real_count;
	gboolean virtual_generic = FALSE;

	/*
	 * Create an array which is passed to the imt trampoline functions.
	 * The array contains MonoMethod-function descriptor pairs, terminated by a NULL entry.
	 */

	real_count = 0;
	for (i = 0; i < count; ++i) {
		MonoIMTCheckItem *item = imt_entries [i];

		if (item->is_equals)
			real_count ++;
		if (item->has_target_code)
			virtual_generic = TRUE;
	}

	/*
	 * Initialize all vtable entries reachable from this imt slot, so the compiled
	 * code doesn't have to check it.
	 */
	for (i = 0; i < count; ++i) {
		MonoIMTCheckItem *item = imt_entries [i];
		int vt_slot;

		if (!item->is_equals || item->has_target_code)
			continue;
		vt_slot = item->value.vtable_slot;
		mini_llvmonly_init_vtable_slot (vtable, vt_slot);
	}

	/* Save the entries into an array */
	buf = (void **)m_class_alloc (vtable->klass, (real_count + 1) * 2 * sizeof (gpointer));
	index = 0;
	for (i = 0; i < count; ++i) {
		MonoIMTCheckItem *item = imt_entries [i];

		if (!item->is_equals)
			continue;

		g_assert (item->key);
		buf [(index * 2)] = item->key;
		if (item->has_target_code)
			buf [(index * 2) + 1] = item->value.target_code;
		else
			buf [(index * 2) + 1] = vtable->vtable [item->value.vtable_slot];
		index ++;
	}
	buf [(index * 2)] = NULL;
	buf [(index * 2) + 1] = fail_tramp;

	/*
	 * Return a function descriptor for a C function with 'buf' as its argument.
	 * It will by called by JITted code.
	 */
	res = (void **)m_class_alloc (vtable->klass, 2 * sizeof (gpointer));
	switch (real_count) {
	case 1:
		res [0] = (gpointer)llvmonly_imt_tramp_1;
		break;
	case 2:
		res [0] = (gpointer)llvmonly_imt_tramp_2;
		break;
	case 3:
		res [0] = (gpointer)llvmonly_imt_tramp_3;
		break;
	default:
		res [0] = (gpointer)llvmonly_imt_tramp;
		break;
	}
	if (virtual_generic || fail_tramp) {
		switch (real_count) {
		case 1:
			res [0] = (gpointer)llvmonly_fallback_imt_tramp_1;
			break;
		case 2:
			res [0] = (gpointer)llvmonly_fallback_imt_tramp_2;
			break;
		default:
			res [0] = (gpointer)llvmonly_fallback_imt_tramp;
			break;
		}
	}
	res [1] = buf;

	return res;
}

gpointer
mini_llvmonly_get_vtable_trampoline (MonoVTable *vt, int slot_index, int index)
{
	if (slot_index < 0) {
		/* Initialize the IMT trampoline to a 'trampoline' so the generated code doesn't have to initialize it */
		// FIXME: Memory management
		gpointer *ftndesc = m_class_alloc0 (vt->klass, 2 * sizeof (gpointer));
		IMTTrampInfo *info = m_class_alloc0 (vt->klass, sizeof (IMTTrampInfo));
		info->vtable = vt;
		info->slot = index;
		ftndesc [0] = (gpointer)mini_llvmonly_initial_imt_tramp;
		ftndesc [1] = info;
		mono_memory_barrier ();
		return ftndesc;
	} else {
		return NULL;
	}
}

static gboolean
is_generic_method_definition (MonoMethod *m)
{
	MonoGenericContext *context;
	if (m->is_generic)
		return TRUE;
	if (!m->is_inflated)
		return FALSE;

	context = mono_method_get_context (m);
	if (!context->method_inst)
		return FALSE;
	if (context->method_inst == mono_method_get_generic_container (((MonoMethodInflated*)m)->declaring)->context.method_inst)
		return TRUE;
	return FALSE;
}

/*
 * resolve_vcall:
 *
 *   Return the executable code for calling vt->vtable [slot].
 * This function is called on a slowpath, so it doesn't need to be fast.
 * This returns an ftnptr by returning the address part, and the arg in the OUT_ARG
 * out parameter.
 */
static gpointer
resolve_vcall (MonoVTable *vt, int slot, MonoMethod *imt_method, gpointer *out_arg, gboolean gsharedvt, MonoError *error)
{
	MonoMethod *m, *generic_virtual = NULL;
	gpointer addr, compiled_method;
	gboolean need_unbox_tramp = FALSE;

	error_init (error);
	/* Same as in common_call_trampoline () */

	/* Avoid loading metadata or creating a generic vtable if possible */
	addr = mono_aot_get_method_from_vt_slot (vt, slot, error);
	return_val_if_nok (error, NULL);
	if (addr && !m_class_is_valuetype (vt->klass))
		return mono_create_ftnptr (addr);

	m = mono_class_get_vtable_entry (vt->klass, slot);

	if (is_generic_method_definition (m)) {
		MonoGenericContext context = { NULL, NULL };
		MonoMethod *declaring;

		if (m->is_inflated)
			declaring = mono_method_get_declaring_generic_method (m);
		else
			declaring = m;

		if (mono_class_is_ginst (m->klass))
			context.class_inst = mono_class_get_generic_class (m->klass)->context.class_inst;
		else
			g_assert (!mono_class_is_gtd (m->klass));

		generic_virtual = imt_method;
		g_assert (generic_virtual);
		g_assert (generic_virtual->is_inflated);
		context.method_inst = ((MonoMethodInflated*)generic_virtual)->context.method_inst;

		m = mono_class_inflate_generic_method_checked (declaring, &context, error);
		mono_error_assert_ok (error); /* FIXME don't swallow the error */
	}

	if (generic_virtual) {
		if (m_class_is_valuetype (vt->klass))
			need_unbox_tramp = TRUE;
	} else {
		if (m_class_is_valuetype (m->klass))
			need_unbox_tramp = TRUE;
	}

	if (m->iflags & METHOD_IMPL_ATTRIBUTE_SYNCHRONIZED)
		m = mono_marshal_get_synchronized_wrapper (m);

	addr = compiled_method = mini_llvmonly_load_method (m, gsharedvt, need_unbox_tramp, out_arg, error);
	mono_error_assert_ok (error);

	if (!gsharedvt && generic_virtual) {
		// FIXME: This wastes memory since add_generic_virtual_invocation ignores it in a lot of cases
		MonoFtnDesc *ftndesc = mini_llvmonly_create_ftndesc (m, addr, out_arg);

		mono_method_add_generic_virtual_invocation (vt, vt->vtable + slot,
													generic_virtual, ftndesc);
	}

	return addr;
}

gpointer
mini_llvmonly_resolve_vcall_gsharedvt (MonoObject *this_obj, int slot, MonoMethod *imt_method, gpointer *out_arg)
{
	g_assert (this_obj);

	ERROR_DECL (error);
	gpointer result = resolve_vcall (this_obj->vtable, slot, imt_method, out_arg, TRUE, error);
	if (!is_ok (error)) {
		MonoException *ex = mono_error_convert_to_exception (error);
		mini_llvmonly_throw_exception ((MonoObject*)ex);
	}
	return result;
}

MonoFtnDesc*
mini_llvmonly_resolve_vcall_gsharedvt_fast (MonoObject *this_obj, int slot)
{
	g_assert (this_obj);

	/*
	 * Virtual calls with gsharedvt signatures are complicated to handle:
	 * - gsharedvt methods cannot be stored in vtable slots since most callers used the normal
	 *   calling convention and we don't want to do a runtime check on every virtual call.
	 * - adding a gsharedvt in wrapper around them and storing that to the vtable wouldn't work either,
	 *   because the wrapper might not exist if all the possible callers are also gsharedvt, since in that
	 *   case, the concrete signature might not exist in the program.
	 * To solve this, allocate a separate vtable which contains entries with gsharedvt calling convs.
	 * either gsharedvt methods, or normal methods with gsharedvt out wrappers.
	 */

	/* Fastpath */
	MonoVTable *vtable = this_obj->vtable;
	MonoVTableEEData *ee_data = get_vtable_ee_data (vtable);
	MonoFtnDesc *ftndesc;

	if (G_LIKELY (ee_data->gsharedvt_vtable)) {
		ftndesc = ee_data->gsharedvt_vtable [slot];
		if (G_LIKELY (ftndesc))
			return ftndesc;
	}

	/* Slowpath */
	alloc_gsharedvt_vtable (vtable);

	ERROR_DECL (error);
	gpointer arg;
	gpointer addr = resolve_vcall (vtable, slot, NULL, &arg, TRUE, error);
	if (!is_ok (error)) {
		MonoException *ex = mono_error_convert_to_exception (error);
		mini_llvmonly_throw_exception ((MonoObject*)ex);
	}

	ftndesc = m_class_alloc0 (vtable->klass, sizeof (MonoFtnDesc));
	ftndesc->addr = addr;
	ftndesc->arg = arg;
	mono_memory_barrier ();
	ee_data->gsharedvt_vtable [slot] = ftndesc;

	return ftndesc;
}

/*
 * mini_llvmonly_resolve_generic_virtual_call:
 *
 *   Resolve a generic virtual call.
 * This function is called on a slowpath, so it doesn't need to be fast.
 */
MonoFtnDesc*
mini_llvmonly_resolve_generic_virtual_call (MonoVTable *vt, int slot, MonoMethod *generic_virtual)
{
	MonoMethod *m;
	gboolean need_unbox_tramp = FALSE;
	ERROR_DECL (error);
	MonoGenericContext context = { NULL, NULL };
	MonoMethod *declaring;

	m = mono_class_get_vtable_entry (vt->klass, slot);

	g_assert (is_generic_method_definition (m));

	if (m->is_inflated)
		declaring = mono_method_get_declaring_generic_method (m);
	else
		declaring = m;

	if (mono_class_is_ginst (m->klass))
		context.class_inst = mono_class_get_generic_class (m->klass)->context.class_inst;
	else
		g_assert (!mono_class_is_gtd (m->klass));

	g_assert (generic_virtual->is_inflated);
	context.method_inst = ((MonoMethodInflated*)generic_virtual)->context.method_inst;

	m = mono_class_inflate_generic_method_checked (declaring, &context, error);
	g_assert (is_ok (error));

	if (m_class_is_valuetype (vt->klass))
		need_unbox_tramp = TRUE;

	/*
	 * This wastes memory but the memory usage is bounded since
	 * mono_method_add_generic_virtual_invocation () eventually builds an imt trampoline for
	 * this vtable slot so we are not called any more for this instantiation.
	 */
	MonoFtnDesc *ftndesc = mini_llvmonly_load_method_ftndesc (m, FALSE, need_unbox_tramp, error);
	mono_error_assert_ok (error);

	mono_method_add_generic_virtual_invocation (vt, vt->vtable + slot,
												generic_virtual, ftndesc);
	return ftndesc;
}

/*
 * mini_llvmonly_resolve_generic_virtual_iface_call:
 *
 *   Resolve a generic virtual/variant iface call on interfaces.
 * This function is called on a slowpath, so it doesn't need to be fast.
 */
MonoFtnDesc*
mini_llvmonly_resolve_generic_virtual_iface_call (MonoVTable *vt, int imt_slot, MonoMethod *generic_virtual)
{
	ERROR_DECL (error);
	MonoMethod *m, *variant_iface;
	MonoFtnDesc *ftndesc;
	gpointer aot_addr;
	gboolean need_unbox_tramp = FALSE;
	gboolean need_rgctx_tramp;
	gpointer *imt;

	imt = (gpointer*)vt - MONO_IMT_SIZE;

	mini_resolve_imt_method (vt, imt + imt_slot, generic_virtual, &m, &aot_addr, &need_rgctx_tramp, &variant_iface, error);
	if (!is_ok (error)) {
		MonoException *ex = mono_error_convert_to_exception (error);
		mini_llvmonly_throw_exception ((MonoObject*)ex);
	}

	if (m_class_is_valuetype (vt->klass))
		need_unbox_tramp = TRUE;

	if (m->iflags & METHOD_IMPL_ATTRIBUTE_SYNCHRONIZED)
		m = mono_marshal_get_synchronized_wrapper (m);

	/*
	 * This wastes memory but the memory usage is bounded since
	 * mono_method_add_generic_virtual_invocation () eventually builds an imt trampoline for
	 * this vtable slot so we are not called any more for this instantiation.
	 */
	ftndesc = mini_llvmonly_load_method_ftndesc (m, FALSE, need_unbox_tramp, error);

	mono_method_add_generic_virtual_invocation (vt, imt + imt_slot,
												variant_iface ? variant_iface : generic_virtual, ftndesc);
	return ftndesc;
}

/*
 * mini_llvmonly_init_vtable_slot:
 *
 *   Initialize slot SLOT of VTABLE.
 * Return the contents of the vtable slot.
 */
gpointer
mini_llvmonly_init_vtable_slot (MonoVTable *vtable, int slot)
{
	ERROR_DECL (error);
	gpointer arg = NULL;
	gpointer addr;
	gpointer *ftnptr;

	addr = resolve_vcall (vtable, slot, NULL, &arg, FALSE, error);
	if (mono_error_set_pending_exception (error))
		return NULL;
	ftnptr = m_class_alloc0 (vtable->klass, 2 * sizeof (gpointer));
	ftnptr [0] = addr;
	ftnptr [1] = arg;
	mono_memory_barrier ();

	vtable->vtable [slot] = ftnptr;

	return ftnptr;
}

/*
 * mini_llvmonly_init_delegate:
 *
 *   Initialize a MonoDelegate object.
 * Similar to mono_delegate_ctor ().
 */
void
mini_llvmonly_init_delegate (MonoDelegate *del, MonoDelegateTrampInfo *info)
{
	ERROR_DECL (error);
	MonoFtnDesc *ftndesc;

	if (info && info->is_virtual) {
		del->method = mono_object_get_virtual_method_internal (del->target, info->method);
		/* Create a new one below for the new class+method pair */
		info = NULL;
	}

	if (!info && !del->method) {
		// Multicast delegate init
		// Have to set the invoke_impl field
		// FIXME: Cache
		MonoMethod *invoke_impl = mono_marshal_get_delegate_invoke (mono_get_delegate_invoke_internal (del->object.vtable->klass), NULL);
		gpointer arg = NULL;
		gpointer addr = mini_llvmonly_load_method_delegate (invoke_impl, FALSE, FALSE, &arg, error);
		mono_error_assert_ok (error);
		del->invoke_impl = mini_llvmonly_create_ftndesc (invoke_impl, addr, arg);
		return;
	}

	if (G_UNLIKELY (!info)) {
		g_assert (del->method);
		info = mono_create_delegate_trampoline_info (del->object.vtable->klass, del->method, FALSE);
	}

	del->method = info->method;

	/* Cache the target method address in MonoDelegateTrampInfo */
	ftndesc = (MonoFtnDesc*)info->method_ptr;

	if (G_UNLIKELY (!ftndesc)) {
		MonoMethod *m = del->method;
		gboolean need_unbox = FALSE;

		if (m->iflags & METHOD_IMPL_ATTRIBUTE_SYNCHRONIZED)
			m = mono_marshal_get_synchronized_wrapper (m);

		if (m_class_is_valuetype (m->klass) && mono_method_signature_internal (m)->hasthis && !(info->invoke_sig->param_count > info->sig->param_count))
			need_unbox = TRUE;

		gpointer arg = NULL;
		gpointer addr = mini_llvmonly_load_method_delegate (m, FALSE, need_unbox, &arg, error);
		if (mono_error_set_pending_exception (error))
			return;
		ftndesc = mini_llvmonly_create_ftndesc (m, addr, arg);
		mono_memory_barrier ();
		//*del->method_code = (guint8*)ftndesc;
		info->method_ptr = ftndesc;
	}
	del->method_ptr = ftndesc->addr;
	del->extra_arg = ftndesc->arg;

	WrapperSubtype subtype = mono_marshal_get_delegate_invoke_subtype (info->invoke, del);

	if (subtype == WRAPPER_SUBTYPE_DELEGATE_INVOKE_BOUND)
		del->bound = TRUE;

	ftndesc = info->invoke_impl;
	if (G_UNLIKELY (!ftndesc) || subtype != WRAPPER_SUBTYPE_NONE) {
		MonoMethod *invoke_impl = mono_marshal_get_delegate_invoke (info->invoke, del);
		gpointer arg = NULL;
		gpointer addr = mini_llvmonly_load_method (invoke_impl, FALSE, FALSE, &arg, error);
		mono_error_assert_ok (error);
		ftndesc = mini_llvmonly_create_ftndesc (invoke_impl, addr, arg);
		if (subtype == WRAPPER_SUBTYPE_NONE) {
			mono_memory_barrier ();
			info->invoke_impl = ftndesc;
		} else {
			// FIXME: Cache
		}
	}
	del->invoke_impl = ftndesc;
}

/*
 * resolve_iface_call:
 *
 *   Return the executable code for the iface method IMT_METHOD called on THIS.
 * This function is called on a slowpath, so it doesn't need to be fast.
 * This returns an ftnptr by returning the address part, and the arg in the OUT_ARG
 * out parameter.
 */
static gpointer
resolve_iface_call (MonoObject *this_obj, int imt_slot, MonoMethod *imt_method, gpointer *out_arg, gboolean caller_gsharedvt, MonoError *error)
{
	MonoVTable *vt;
	gpointer *imt;
	MonoMethod *impl_method, *generic_virtual = NULL, *variant_iface = NULL;
	gpointer addr, aot_addr;
	gboolean need_rgctx_tramp = FALSE, need_unbox_tramp = FALSE;

	error_init (error);
	if (!this_obj)
		/* The caller will handle it */
		return NULL;

	vt = this_obj->vtable;
	imt = (gpointer*)vt - MONO_IMT_SIZE;

	mini_resolve_imt_method (vt, imt + imt_slot, imt_method, &impl_method, &aot_addr, &need_rgctx_tramp, &variant_iface, error);
	return_val_if_nok (error, NULL);

	if (imt_method->is_inflated && ((MonoMethodInflated*)imt_method)->context.method_inst)
		generic_virtual = imt_method;

	if (generic_virtual || variant_iface) {
		if (m_class_is_valuetype (vt->klass)) /*FIXME is this required variant iface?*/
			need_unbox_tramp = TRUE;
	} else {
		if (m_class_is_valuetype (impl_method->klass))
			need_unbox_tramp = TRUE;
	}

	addr = mini_llvmonly_load_method (impl_method, caller_gsharedvt, need_unbox_tramp, out_arg, error);
	mono_error_assert_ok (error);
	g_assert (addr);

	if (generic_virtual || variant_iface) {
		MonoMethod *target = generic_virtual ? generic_virtual : variant_iface;

		mono_method_add_generic_virtual_invocation (vt, imt + imt_slot,
													target, addr);
	}

	return addr;
}

gpointer
mini_llvmonly_resolve_iface_call_gsharedvt (MonoObject *this_obj, int imt_slot, MonoMethod *imt_method, gpointer *out_arg)
{
	ERROR_DECL (error);

	// Fastpath
	MonoVTable *vtable = this_obj->vtable;
	MonoVTableEEData* ee_data = get_vtable_ee_data (vtable);
	gpointer *gsharedvt_imt = NULL;
	MonoFtnDesc *ftndesc;

	if (G_LIKELY (ee_data && ee_data->gsharedvt_vtable)) {
		gsharedvt_imt = ((gpointer*)ee_data->gsharedvt_vtable) - MONO_IMT_SIZE;

		// Use a 1 element imt entry for now, i.e. cache one method per IMT slot
		gpointer *entries = gsharedvt_imt [imt_slot];
		if (G_LIKELY (entries && entries [0] == imt_method)) {
			ftndesc = entries [1];
			*out_arg = ftndesc->arg;
			return ftndesc->addr;
		}
	}

	alloc_gsharedvt_vtable (vtable);
	gsharedvt_imt = ((gpointer*)ee_data->gsharedvt_vtable) - MONO_IMT_SIZE;

	gpointer addr = resolve_iface_call (this_obj, imt_slot, imt_method, out_arg, TRUE, error);
	if (!is_ok (error)) {
		MonoException *ex = mono_error_convert_to_exception (error);
		mini_llvmonly_throw_exception ((MonoObject*)ex);
	}

	if (!gsharedvt_imt [imt_slot]) {
		ftndesc = m_class_alloc0 (vtable->klass, sizeof (MonoFtnDesc));
		ftndesc->addr = addr;
		ftndesc->arg = *out_arg;

		gpointer *arr = m_class_alloc0 (vtable->klass, sizeof (gpointer) * 2);
		arr [0] = imt_method;
		arr [1] = ftndesc;
		mono_memory_barrier ();
		gsharedvt_imt [imt_slot] = arr;
	}

	return addr;
}

/* Called from LLVM code to initialize a method */
// FIXME: This should be somewhere else
void
mini_llvm_init_method (MonoAotFileInfo *info, gpointer aot_module, gpointer method_info, MonoVTable *vtable)
{
	gboolean res;
	MonoAotModule *amodule = (MonoAotModule *)aot_module;
	ERROR_DECL (error);

	res = mono_aot_init_llvm_method (amodule, method_info, vtable ? vtable->klass : NULL, error);
	if (!res || !is_ok (error)) {
		MonoException *ex = mono_error_convert_to_exception (error);
		if (ex) {
			/* Its okay to raise in llvmonly mode */
			if (mono_llvm_only) {
				mini_llvmonly_throw_exception ((MonoObject*)ex);
			} else {
				mono_set_pending_exception (ex);
			}
		}
	}
}

static GENERATE_GET_CLASS_WITH_CACHE (nullref, "System", "NullReferenceException")
static GENERATE_GET_CLASS_WITH_CACHE (index_out_of_range, "System", "IndexOutOfRangeException")
static GENERATE_GET_CLASS_WITH_CACHE (invalid_cast, "System", "InvalidCastException")

/*
 * mono_wasm_seq_fence:
 *
 *   The llvm-only AOT's lowering of a SEQ OP_MEMORY_BARRIER on wasm (mini-llvm.c). LLVM's `fence seq_cst` becomes
 * atomic.fence, which Binaryen's --precompute deletes at link; mono_memory_barrier () is an atomic exchange on
 * wasm, which it cannot (mono-memory-model.h, R343). Without this, IKVM's Thread.MemoryBarrier around every Java
 * volatile access in the AOT'd class library compiled to nothing.
 */
void
mono_wasm_seq_fence (void)
{
	mono_memory_barrier ();
}

/*
 * mono_wasm_weak_fence:
 *
 *   The same for an ACQ or REL OP_MEMORY_BARRIER, which only a host with a weak memory model needs.
 */
void
mono_wasm_weak_fence (void)
{
	mono_memory_barrier_weak_host ();
}

void
mini_llvmonly_throw_nullref_exception (void)
{
	MonoClass *klass = mono_class_get_nullref_class ();

	guint32 ex_token_index = m_class_get_type_token (klass) - MONO_TOKEN_TYPE_DEF;

	mini_llvmonly_throw_corlib_exception (ex_token_index);
}

void
mini_llvmonly_throw_aot_failed_exception (const char *name)
{
	char *msg = g_strdup_printf ("AOT Compilation failed for method '%s'.", name);
	MonoException *ex = mono_get_exception_execution_engine (msg);
	g_free (msg);
	mini_llvmonly_throw_exception ((MonoObject*)ex);
}

void
mini_llvmonly_throw_index_out_of_range_exception (void)
{
	MonoClass *klass = mono_class_get_index_out_of_range_class ();

	guint32 ex_token_index = m_class_get_type_token (klass) - MONO_TOKEN_TYPE_DEF;

	mini_llvmonly_throw_corlib_exception (ex_token_index);
}

/* R302 cast-failure diagnostic, defined in mini-wasm-diagnostics.inc. That lives in mini-wasm.c's HOST_BROWSER
 * region, which mono-aot-cross does not link although it links this file -- hence the guard at every call. */
#if HOST_BROWSER
void mono_wasm_jit_note_invalid_cast (const char *site, MonoObject *obj, MonoClass *klass, MonoMethod *method);
#define WJ_NOTE_CAST(site, obj, klass, method) mono_wasm_jit_note_invalid_cast ((site), (MonoObject *) (obj), (klass), (method))
#else
#define WJ_NOTE_CAST(site, obj, klass, method) do { } while (0)
#endif

void
mini_llvmonly_throw_invalid_cast_exception (void)
{
	WJ_NOTE_CAST ("aot-raise", NULL, NULL, NULL);
	MonoClass *klass = mono_class_get_invalid_cast_class ();

	guint32 ex_token_index = m_class_get_type_token (klass) - MONO_TOKEN_TYPE_DEF;

	mini_llvmonly_throw_corlib_exception (ex_token_index);
}

void
mini_llvmonly_interp_entry_gsharedvt (gpointer imethod, gpointer res, gpointer *args)
{
	mini_get_interp_callbacks ()->entry_llvmonly (res, args, imethod);
}
