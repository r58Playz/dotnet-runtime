/*
 * interp-prebuild.inc: compile methods nobody called, by name, while the program is built.
 *
 * The code of a saved body (mini-wasm-codeimage.inc) fits one build of the runtime and its settings, so a build makes its own: it runs
 * the runtime it just linked in Node, which has the emitter, the layouts and the function table that code is for, and hands it a list of methods.
 * A session that runs the program with MONO_WASM_JIT_CODE_IMAGE & 4 prints their names (WASM_JIT_CIN) as it saves their bodies, to
 * make that list of. A name is of metadata's own words (assembly, type, method, signature, type arguments), so it outlives a build of the
 * assembly, as a token does not. One that names nothing any more is passed over.
 *
 * Nothing of a listed method runs. What a body may assume (a class is initialized, a field has its value) is true of much less
 * here than in a session, so these have more checks in them than recorded ones, and fewer reasons not to be used.
 */

/* METHOD's name for mono_wasm_jit_prebuild: its type, its own, its signature and its type arguments, a tab between them. Of wrappers and
 * methods made at run time NULL. The caller frees it. */
EMSCRIPTEN_KEEPALIVE char *
mono_wasm_jit_prebuild_name (MonoMethod *method)
{
	MonoMethod *def = method->is_inflated ? ((MonoMethodInflated *) method)->declaring : method;
	MonoGenericContext *context = method->is_inflated ? mono_method_get_context (method) : NULL;
	GString *name;
	char *s;

	if (method->wrapper_type != MONO_WRAPPER_NONE || method->dynamic || image_is_dynamic (m_class_get_image (method->klass)))
		return NULL;
	name = g_string_new (NULL);
	s = mono_type_get_name_full (m_class_get_byval_arg (method->klass), MONO_TYPE_NAME_FORMAT_ASSEMBLY_QUALIFIED);
	g_string_append (name, s);
	g_free (s);
	s = mono_signature_get_desc (mono_method_signature_internal (def), TRUE);
	g_string_append_printf (name, "\t%s\t%s", def->name, s);
	g_free (s);
	for (guint i = 0; context && context->method_inst && i < context->method_inst->type_argc; ++i) {
		s = mono_type_get_name_full (context->method_inst->type_argv [i], MONO_TYPE_NAME_FORMAT_ASSEMBLY_QUALIFIED);
		g_string_append_printf (name, "\t%s", s);
		g_free (s);
	}
	return g_string_free (name, FALSE);
}

/* Prints it for a list. Of a method that is entered through a loop, too, whose body for that cannot be saved (interp.c wj_osr_compile): few may
 * call it, and all it does would be interpreted. */
void
mono_wasm_jit_prebuild_print (MonoMethod *method)
{
	char *name = mono_wasm_jit_prebuild_name (method);
	if (name)
		printf ("WASM_JIT_CIN\t%s\t.\n", name);
	g_free (name);
}

/* The method NAME is of, or NULL. */
static MonoMethod *
wj_prebuild_find (const char *name, MonoError *error)
{
	char **part = g_strsplit (name, "\t", -1);
	int n = g_strv_length (part);
	MonoMethod *found = NULL, *m;
	MonoType *type = n >= 3 ? mono_reflection_type_from_name_checked (part [0], mono_alc_get_default (), NULL, error) : NULL;

	if (type) {
		MonoClass *klass = mono_class_from_mono_type_internal (type);
		gpointer iter = NULL;
		while (!found && (m = mono_class_get_methods (klass, &iter))) {
			MonoMethod *def = m->is_inflated ? ((MonoMethodInflated *) m)->declaring : m;
			if (!strcmp (def->name, part [1]) && mono_method_signature_checked (def, error)) {
				char *s = mono_signature_get_desc (mono_method_signature_internal (def), TRUE);
				if (!strcmp (s, part [2]))
					found = m;
				g_free (s);
			}
			mono_error_cleanup (error);
			error_init_reuse (error);
		}
		if (found && n > 3) {
			MonoType **args = g_new0 (MonoType *, n - 3);
			MonoGenericContext context = { mono_class_is_ginst (klass) ? mono_class_get_generic_class (klass)->context.class_inst : NULL, NULL };
			int i;
			for (i = 0; i < n - 3 && (args [i] = mono_reflection_type_from_name_checked (part [i + 3], mono_alc_get_default (), NULL, error)); ++i);
			if (i == n - 3) {
				context.method_inst = mono_metadata_get_generic_inst (n - 3, args);
				found = mono_class_inflate_generic_method_full_checked (found->is_inflated ? ((MonoMethodInflated *) found)->declaring : found, klass, &context, error);
			} else
				found = NULL;
			g_free (args);
		}
	}
	g_strfreev (part);
	return is_ok (error) ? found : NULL;
}

/* Compiles the method NAME is of. 1: done, now or before. 0: no such method. -1: the JIT refuses it, and *WHY says for what. A method with AOT
 * code is refused too, as a start would never compile it: AOT'd CoreLib was told that there are vectors and the JIT says that there are none,
 * and a method of one kind may throw when called from the other. */
EMSCRIPTEN_KEEPALIVE int
mono_wasm_jit_prebuild (const char *name, const char **why)
{
	static __thread char opcode [32];
	int result = 0;
	MONO_ENTER_GC_UNSAFE;
	ERROR_DECL (error);
	MonoMethod *method = wj_prebuild_find (name, error);
	*why = NULL;
	mono_error_cleanup (error);
	if (method && !method->is_generic && !mono_class_is_gtd (method->klass)) {
		InterpMethod *im = mono_interp_get_imethod (method);
		if (im->wasm_jit_fslot > 0)
			result = 1;
		else if (mono_interp_jit_call_supported (method, mono_method_signature_internal (method))) {
			result = -1;
			*why = "has AOT code";
		} else {
			MonoWasmJitResult r;
			result = wasm_jit_compile_publish (im, &r, FALSE) == WASM_JIT_COMPILE_JITTED ? 1 : -1;
			*why = r.fail_reason;
			if (r.fail_reason && !strcmp (r.fail_reason, "unsupported opcode") && r.bail > 0) {
				g_snprintf (opcode, sizeof (opcode), "unsupported opcode %d", r.bail);   /* this build has no names of them */
				*why = opcode;
			}
		}
	}
	MONO_EXIT_GC_UNSAFE;
	return result;
}
