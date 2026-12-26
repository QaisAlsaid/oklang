#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "okcompiler.h"
#include "okdebug.h"
#include "okdef.h"
#include "okgc.h"
#include "okobject.h"
#include "okstring.h"
#include "okutils.h"
#include "okvalue.h"

typedef enum {
  VARIABLE_DECLRATION_FLAGS_NONE = 0,
  VARIABLE_DECLARATION_FLAGS_MUTABLE = 1 << 0,
  VARIABLE_DECLARATION_FLAGS_GLOBAL = 1 << 1,
} variable_declaration_flags;
typedef uint8_t variable_declaration_flags_t;

typedef struct {
  ok_string_view identifier;
  variable_declaration_flags_t flags;
} variable_declaration;

#define SR_IS_KEY_EMPTY(key, userdata) ((key).chars == NULL)
#define SR_SET_KEY_EMPTY(key, userdata)                                                                                \
  do {                                                                                                                 \
    (key)->chars = NULL;                                                                                               \
    (key)->info = 0;                                                                                                   \
  } while (0)
#define SR_KEY_CLONE(probe, userdata) (create_string_from_string_view(probe, ((allocators*)userdata)))
#define SR_KEY_DEINIT(key, userdata) (string_deinit(key, ((allocators*)userdata)))
#define SR_VALUE_DEINIT(value, userdata)
#define SR_PROBE_HASH(probe, userdata) (default_hash_str(probe))
#define SR_PROBE_MATCHES(probe, key, userdata)                                                                         \
  (ok_string_view_get_length(&(probe)) == string_get_length(&(key)) &&                                                 \
   memcmp((key).chars, (probe).chars, ok_string_view_get_length(&(probe))) == 0)

MAP_DEFINE(scope_registers,
           string,
           uint16_t,
           ok_string_view,
           hash_t,
           SR_IS_KEY_EMPTY,
           SR_SET_KEY_EMPTY,
           SR_KEY_CLONE,
           SR_KEY_DEINIT,
           SR_VALUE_DEINIT,
           SR_PROBE_HASH,
           SR_PROBE_MATCHES)

static void register_allocator_init(register_allocator* p_regalloc, allocators* p_alloc) {
  p_regalloc->registers_count = 0;
  p_regalloc->local_top = 0;
  p_regalloc->temp_top = 0;
  p_regalloc->alloc = p_alloc;
  registers_init(&p_regalloc->registers, p_alloc, NULL);
}

static void register_allocator_deinit(register_allocator* p_regalloc) {
  registers_deinit(&p_regalloc->registers);
  register_allocator_init(p_regalloc, p_regalloc->alloc);
}

static bool register_allocator_allocate_local(register_allocator* p_regalloc, _register* p_out) {
  if (p_regalloc->local_top >= REGISTERS_MAX) {
    p_out->errors = REGISTER_OVERFLOW;
    return false;
  }
  p_regalloc->registers.count = p_regalloc->local_top;
  p_out->index = p_regalloc->local_top;
  p_out->flags |= REGISTER_FLAG_LOCAL;
  p_out->errors = REGISTER_OK;

  if (!registers_append(&p_regalloc->registers, *p_out)) {
    p_out->errors = REGISTER_ALLOCATION_FAILED;
    return false;
  }
  p_regalloc->temp_top = ++p_regalloc->local_top;
  p_regalloc->registers_count++;
  return true;
}

static bool register_allocator_allocate_temp(register_allocator* p_regalloc, _register* p_out) {
  if (p_regalloc->registers_count >= REGISTERS_MAX) {
    p_out->errors = REGISTER_OVERFLOW;
    return false;
  }
  p_out->index = p_regalloc->temp_top;
  p_out->flags = REGISTER_FLAG_NONE;
  p_out->errors = REGISTER_OK;
  if (!registers_append(&p_regalloc->registers, *p_out)) {
    p_out->errors = REGISTER_ALLOCATION_FAILED;
    return false;
  }
  if (++p_regalloc->temp_top > p_regalloc->registers_count) {
    p_regalloc->registers_count = p_regalloc->temp_top;
  }
  return true;
}

static void register_allocator_rollback_local(register_allocator* p_regalloc) {
  p_regalloc->registers.count = p_regalloc->temp_top = --p_regalloc->local_top;
}

// static void register_allocator_rollback_temp(register_allocator* p_regalloc) {
//   p_regalloc->registers.count = --p_regalloc->temp_top;
// }

static void register_allocator_reset_temps(register_allocator* p_regalloc, uint32_t p_checkpoint) {
  p_regalloc->temp_top = p_checkpoint;
  p_regalloc->registers.count = p_checkpoint;
}

static void register_allocator_reset_locals(register_allocator* p_regalloc, uint32_t p_checkpoint) {
  p_regalloc->local_top = p_checkpoint;
  p_regalloc->temp_top = p_checkpoint;
  p_regalloc->registers.count = p_checkpoint;
}

static void scope_init(scope* p_scope, uint32_t p_checkpoint, allocators* p_alloc) {
  scope_registers_init(&p_scope->registers_table, p_alloc, p_alloc);
  uint16_array_init(&p_scope->registers, p_alloc, NULL);
  p_scope->registers_checkpoint = p_checkpoint;
  p_scope->captures_any = false;
}

static void scope_deinit(scope* p_scope, allocators* p_alloc) {
  (void)p_alloc;
  scope_registers_deinit(&p_scope->registers_table);
  uint16_array_deinit(&p_scope->registers);
  p_scope->registers_checkpoint = 0;
}

static void loop_context_init(loop_context* p_context, allocators* p_alloc) {
  p_context->break_target = 0;
  p_context->continue_target = 0;
  p_context->continue_forward = false;
  uint16_array_init(&p_context->continues, p_alloc, NULL);
  uint16_array_init(&p_context->breaks, p_alloc, NULL);
}

static void loop_context_deinit(loop_context* p_context, allocators* p_alloc) {
  uint16_array_deinit(&p_context->continues);
  uint16_array_deinit(&p_context->breaks);
  loop_context_init(p_context, p_alloc);
}

static inline void pop_loop_context(compile_context* p_ctx, allocators* p_alloc) {
  loop_context_deinit(&p_ctx->loop_stack.data[p_ctx->loop_stack.count - 1], p_alloc);
  ASSERT(loop_stack_pop(&p_ctx->loop_stack));
}

static void compile_context_init(compile_context* p_context,
                                 object_function* p_obj_function,
                                 function_type p_type,
                                 allocators* p_alloc) {
  register_allocator_init(&p_context->register_allocator, p_alloc);
  upvalues_init(&p_context->upvalues, p_alloc, NULL);
  scopes_init(&p_context->scopes, p_alloc, p_alloc);
  loop_stack_init(&p_context->loop_stack, p_alloc, p_alloc);
  p_context->function.function = p_obj_function;
  p_context->function.type = p_type;
}

static void compile_context_deinit(compile_context* p_context, allocators* p_alloc) {
  (void)p_alloc;
  loop_stack_deinit(&p_context->loop_stack);
  scopes_deinit(&p_context->scopes);
  upvalues_deinit(&p_context->upvalues);
  register_allocator_deinit(&p_context->register_allocator);
  p_context->function.function = NULL;
  p_context->function.type = FUNCTION_NONE;
}

ARRAY_DEFINE(registers, _register, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(upvalues, upvalue, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(scopes, scope, scope_deinit)
ARRAY_DEFINE(compile_contexts, compile_context, compile_context_deinit)
ARRAY_DEFINE(uint16_array, uint16_t, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(loop_stack, loop_context, loop_context_deinit)

static void error_at_noted(compiler* p_compiler,
                           const ast_node* p_author,
                           const ok_string_view p_message,
                           const ok_string_view p_note) {
  report_at_noted(&p_compiler->panic,
                  &p_compiler->had_error,
                  p_author->node_type == AST_EOF_STATEMENT,
                  p_compiler->source,
                  &p_author->token,
                  REPORT_SEVERITY_ERROR,
                  p_message,
                  p_note);
}

static void error_at(compiler* p_compiler, const ast_node* p_author, const ok_string_view p_message) {
  error_at_noted(p_compiler, p_author, p_message, ok_create_string_view(NULL, 0, false));
}

static void report_oom(compiler* p_compiler, const ast_node* p_author) {
  error_at(p_compiler, p_author, ok_create_string_view("out of memory.", OK_STRING_VIEW_CALCULATE_LENGTH, true));
}

static inline compile_context* current_context(compiler* p_compiler) {
  ASSERT(p_compiler->contexts.count > 0);
  return &p_compiler->contexts.data[p_compiler->contexts.count - 1];
}

static inline scope* current_scope(compiler* p_compiler) {
  compile_context* ctx = current_context(p_compiler);
  ASSERT(ctx != NULL);
  ASSERT(ctx->scopes.count > 0);
  return &ctx->scopes.data[ctx->scopes.count - 1];
}

static inline chunk* current_chunk(compiler* p_compiler) {
  compile_context* ctx = current_context(p_compiler);
  ASSERT(ctx != NULL);
  ASSERT(ctx->function.function != NULL);
  return &ctx->function.function->chunk;
}

static inline bool emit_word(compiler* p_compiler, word p_word, ast_node* p_author) {
  chunk* ck = current_chunk(p_compiler);
  return chunk_write_word(ck, p_word, p_author->token.line_info);
}

// TODO: any function that takes author should be a contract that it will report its errors as well!
static inline bool emit_word2(compiler* p_compiler, word2 p_words, ast_node* p_author) {
  chunk* ck = current_chunk(p_compiler);
  return chunk_write_word2(ck, p_words, p_author->token.line_info);
}

static bool emit_default_return(compiler* p_compiler, ast_node* p_author) {
  return emit_word(p_compiler, encode_oppA(OP_RETURN_1, true, 0), p_author);
}

static bool begin_scope(compiler* p_compiler, ast_node* p_author) {
  scope scp;
  scope_init(&scp, current_context(p_compiler)->register_allocator.local_top, p_compiler->alloc);
  if (!scopes_append(&current_context(p_compiler)->scopes, scp)) {
    report_oom(p_compiler, p_author);
    scope_deinit(&scp, p_compiler->alloc);
    return false;
  }
  return true;
}

static bool cleanup_scope(compiler* p_compiler, scope* p_scope, ast_node* p_author) {
  if (p_scope->captures_any) {
    if (!emit_word(p_compiler, encode_oppA(OP_CLOSE_UPVALUES, false, p_scope->registers_checkpoint), p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  }
  return true;
}

static bool end_scope(compiler* p_compiler, ast_node* p_author) {
  compile_context* ctx = current_context(p_compiler);
  scope* scp = current_scope(p_compiler);
  bool status = true;
  if (!cleanup_scope(p_compiler, scp, p_author)) {
    status = false;
  }
  register_allocator_reset_locals(&ctx->register_allocator, scp->registers_checkpoint);
  scope_deinit(scp, p_compiler->alloc);
  ASSERT(scopes_pop(&ctx->scopes));
  return status;
}

static bool
begin_context(compiler* p_compiler, ok_string_view p_name, function_type p_type, uint8_t p_arity, ast_node* p_author) {
  compile_context ctx;
  allocators* alloc = p_compiler->alloc;
  object_specs s = {alloc, p_compiler->objects_store};
  object_string* obj_str = create_object_string(p_name, &s);
  if (obj_str == NULL) {
    report_oom(p_compiler, p_author);
    return false;
  }
  gc_guard_up(alloc->gc, OBJECT_AS_VALUE(obj_str));
  object_function* obj_fu = create_object_function(obj_str, p_arity, &s);
  gc_guard_down(alloc->gc);
  if (obj_fu == NULL) {
    report_oom(p_compiler, p_author);
    return false;
  }
  gc_guard_up(alloc->gc, OBJECT_AS_VALUE(obj_fu));
  compile_context_init(&ctx, obj_fu, p_type, alloc);
  const bool res = compile_contexts_append(&p_compiler->contexts, ctx);
  gc_guard_down(alloc->gc);
  if (!res) {
    compile_context_deinit(&ctx, alloc);
    report_oom(p_compiler, p_author);
  }
  return res;
}

static inline void end_context(compiler* p_compiler) {
  compile_context_deinit(&p_compiler->contexts.data[p_compiler->contexts.count - 1], p_compiler->alloc);
  ASSERT(compile_contexts_pop(&p_compiler->contexts));
}

static _register add_local(compiler* p_compiler, const variable_declaration p_declration, ast_node* p_author) {
  register_flags flags =
      REGISTER_FLAG_LOCAL | REGISTER_FLAG_UNINITIALIZED |
      ((p_declration.flags & VARIABLE_DECLARATION_FLAGS_MUTABLE) != 0 ? REGISTER_FLAG_MUTABLE : REGISTER_FLAG_NONE);
  _register reg = {0, flags, REGISTER_OK};
  allocators* alloc = p_compiler->alloc;
  compile_context* ctx = current_context(p_compiler);
  scope* scp = current_scope(p_compiler);
  uint16_t* resolved = scope_registers_get(&scp->registers_table, p_declration.identifier);
  if (resolved == NULL) {
    register_allocator_allocate_local(&ctx->register_allocator, &reg);
    if (reg.errors != REGISTER_OK) {
      if (reg.errors == REGISTER_OVERFLOW) {
        string note = asprint(alloc, "limit is: %d.", REGISTERS_MAX);
        error_at_noted(
            p_compiler,
            p_author,
            ok_create_string_view("too many local variables in function.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
            ok_create_string_view_from_string(note));
        string_deinit(&note, alloc);
        reg.errors = REGISTER_OVERFLOW;
        return reg;
      } else if (reg.errors == REGISTER_ALLOCATION_FAILED) {
        report_oom(p_compiler, p_author);
        return reg;
      }
    }
    reg.flags |=
        REGISTER_FLAG_UNINITIALIZED |
        ((p_declration.flags & VARIABLE_DECLARATION_FLAGS_MUTABLE) != 0 ? REGISTER_FLAG_MUTABLE : REGISTER_FLAG_NONE);

    if (!uint16_array_append(&scp->registers, reg.index)) {
      report_oom(p_compiler, p_author);
      register_allocator_rollback_local(&ctx->register_allocator);
      return reg;
    }
    if (!scope_registers_set(&scp->registers_table, p_declration.identifier, reg.index)) {
      report_oom(p_compiler, p_author);
      uint16_array_pop(&scp->registers);
      register_allocator_rollback_local(&ctx->register_allocator);
      return reg;
    }
    return reg;
  }
  string name = create_string_from_string_view(p_declration.identifier, alloc);
  string message = asprint(alloc, "redefining local: '%s' in the same scope.", name.chars);
  error_at(p_compiler, p_author, ok_create_string_view_from_string(message));
  string_deinit(&message, alloc);
  string_deinit(&name, alloc);
  reg.errors = REGISTER_REDEFINED_LOCAL;
  return reg;
}

static bool compile_root(compiler* p_compiler, ast_root* p_root);
static bool compile_statement(compiler* p_compiler, ast_statement* p_statement);
static bool compile_expression(compiler* p_compiler,
                               ast_expression* p_expression,
                               _register p_dest,
                               uint32_t p_requested_count,
                               expression_result* p_out);

static bool compile_let_declration(compiler* p_compiler, ast_let_declaration* p_let);
static bool compile_function_declaration(compiler* p_compiler, ast_function_declaration* p_fu);

static bool compile_expression_statement(compiler* p_compiler, ast_expression_statement* p_expression_statement);
static bool compile_eof_statement(compiler* p_compiler, ast_eof_statement* p_eof);
static bool compile_print_statement(compiler* p_compiler, ast_print_statement* p_print);
static bool compile_compound_statement(compiler* p_compiler, ast_compound_statement* p_compound);
static bool compile_if_statement(compiler* p_compiler, ast_if_statement* p_if);
static bool compile_while_statement(compiler* p_compiler, ast_while_statement* p_while);
static bool compile_for_statement(compiler* p_compiler, ast_for_statement* p_for);
static bool compile_control_flow_statement(compiler* p_compiler, ast_control_flow_statement* p_control);
static bool compile_return_statement(compiler* p_compiler, ast_return_statement* p_return);

static bool compile_identifier(compiler* p_compiler,
                               ast_identifier_expression* p_identifier,
                               _register p_dest,
                               uint32_t p_requested_count,
                               expression_result* p_out);
static bool compile_number_expression(compiler* p_compiler,
                                      ast_number_expression* p_number,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out);
static bool compile_string_expression(compiler* p_compiler,
                                      ast_string_expression* p_string,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out);
static bool compile_prefix_unary_expression(compiler* p_compiler,
                                            ast_prefix_unary_expression* p_prefix,
                                            _register p_dest,
                                            uint32_t p_requested_count,
                                            expression_result* p_out);
static bool compile_infix_binary_expression(compiler* p_compiler,
                                            ast_infix_binary_expression* p_infix,
                                            _register p_dest,
                                            uint32_t p_requested_count,
                                            expression_result* p_out);
static bool compile_assign_expression(compiler* p_compiler,
                                      ast_assign_expression* p_assign,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out);
static bool compile_call_expression(compiler* p_compiler,
                                    ast_call_expression* p_call,
                                    _register p_dest,
                                    uint32_t p_requested_count,
                                    expression_result* p_out);
static bool compile_array_expression(compiler* p_compiler,
                                     ast_array_expression* p_array,
                                     _register p_dest,
                                     uint32_t p_requested_count,
                                     expression_result* p_out);
static bool compile_subscript_expression(compiler* p_compiler,
                                         ast_subscript_expression* p_subscript,
                                         _register p_dest,
                                         uint32_t p_requested_count,
                                         expression_result* p_out);
static bool compile_postfix_unary_expression(compiler* p_compiler,
                                             ast_postfix_unary_expression* p_postfix,
                                             _register p_dest,
                                             uint32_t p_requested_count,
                                             expression_result* p_out);
static bool compile_boolean_expression(compiler* p_compiler,
                                       ast_boolean_expression* p_boolean,
                                       _register p_dest,
                                       uint32_t p_requested_count,
                                       expression_result* p_out);
static bool compile_null_expression(compiler* p_compiler,
                                    ast_null_expression* p_null,
                                    _register p_dest,
                                    uint32_t p_requested_count,
                                    expression_result* p_out);
static bool compile_function_expression(compiler* p_compiler,
                                        ast_function_expression* p_fu,
                                        _register p_dest,
                                        uint32_t p_requested_count,
                                        expression_result* p_out);

static bool compile_function_impl(compiler* p_compiler,
                                  ok_string_view p_name,
                                  function_type p_type,
                                  ast_bindings_list p_params,
                                  ast_statement* p_body,
                                  _register p_dest,
                                  expression_result* p_out,
                                  ast_node* p_author);

void compiler_init(compiler* p_compiler, compiler_specs p_specs) {
  p_compiler->objects_store = p_specs.objects_store;
  p_compiler->had_error = false;
  p_compiler->panic = false;
  p_compiler->alloc = p_specs.alloc;
  p_compiler->globals_store = p_specs.globals_store;
  compile_contexts_init(&p_compiler->contexts, p_compiler->alloc, p_compiler->alloc);
}

void compiler_deinit(compiler* p_compiler) {
  p_compiler->source = NULL;
  p_compiler->objects_store = NULL;
  p_compiler->globals_store = NULL;
  p_compiler->had_error = false;
  p_compiler->panic = false;
  compile_contexts_deinit(&p_compiler->contexts);
}

compile_result compiler_compile(compiler* p_compiler, compile_specs p_specs) {
  compile_result result;
  result.function = NULL;
  result.status = COMPILE_ERROR;
  p_compiler->source = p_specs.source;
  variable_declaration decl = {.identifier = ok_create_string_view("", 0, true),
                               .flags = VARIABLE_DECLRATION_FLAGS_NONE};
  if (!begin_context(p_compiler,
                     ok_create_string_view("<main>", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                     FUNCTION_SCRIPT,
                     0,
                     (ast_node*)p_specs.root)) {
    goto ret;
  }
  if (!begin_scope(p_compiler, (ast_node*)p_specs.root)) {
    goto ret;
  }
  if (!IS_REGISTER_VALID(add_local(p_compiler, decl, (ast_node*)p_specs.root))) {
    goto ret;
  }
  bool res = compile_root(p_compiler, p_specs.root);
  result.function = current_context(p_compiler)->function.function;
  result.function->registers = current_context(p_compiler)->register_allocator.registers_count;
  res &= emit_default_return(p_compiler, (ast_node*)p_specs.root);
  res &= end_scope(p_compiler, (ast_node*)p_specs.root);
  end_context(p_compiler);
  if (p_compiler->had_error == false && res != false) {
    result.status = COMPILE_OK;
#if defined(OK_DEBUG_DUMP_CODE)
    disassembler disassembler;
    disassembler_specs specs = {.chunk = &result.function->chunk, .globals_store = p_compiler->globals_store};
    disassembler_init(&disassembler, specs);
    debug_disassemble_chunk(&disassembler, "<main>");
    disassembler_deinit(&disassembler);
#endif // defined (OK_DEBUG_DUMP_CODE)
  }
ret: {
  compiler_specs specs = {.alloc = p_compiler->alloc,
                          .objects_store = p_compiler->objects_store,
                          .globals_store = p_compiler->globals_store};
  compiler_deinit(p_compiler);
  compiler_init(p_compiler, specs);
  return result;
}
}

constant add_constant(compiler* p_compiler, value p_value, ast_node* p_author) {
  chunk* chunk = current_chunk(p_compiler);
  constant index = chunk_add_constant(chunk, p_value, p_author->token.line_info);
  allocators* alloc = p_compiler->alloc;
  if (!IS_CONSTANT_VALID(index)) {
    if (index.errors == CONSTANT_OVERFLOW) {
      string note = asprint(alloc, "limit is: %d", CONSTANTS_MAX);
      error_at_noted(
          p_compiler,
          p_author,
          ok_create_string_view("too many constants in single function.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
          ok_create_string_view_from_string(note));
      string_deinit(&note, alloc);
    } else if (index.errors == CONSTANT_ALLOCATION_FAILED) {
      report_oom(p_compiler, p_author);
    }
  }
  return index;
}

static bool compile_root(compiler* p_compiler, ast_root* p_root) {
  bool res = true;
  for (uint32_t i = 0; i < p_root->statements.count; ++i) {
    res &= compile_statement(p_compiler, (ast_statement*)p_root->statements.data[i]);
    p_compiler->panic = false;
  }
  return res;
}

static bool compile_statement(compiler* p_compiler, ast_statement* p_statement) {
  ASSERT_MSG(p_statement->node.node_type >= AST_RANGE_STATEMENT_BEGIN &&
                 p_statement->node.node_type <= AST_RANGE_STATEMENT_END,
             "invalid statement.");
  register_allocator* regalloc = &current_context(p_compiler)->register_allocator;
  bool result;
  switch (p_statement->node.node_type) {
  case AST_EMPTY_STATEMENT:
    ASSERT_MSG(false, "empty statement leaked to compiler.");
    result = false;
    break;
  case AST_EXPRESSION_STATEMENT:
    result = compile_expression_statement(p_compiler, (ast_expression_statement*)p_statement);
    break;
  case AST_PRINT_STATEMENT:
    result = compile_print_statement(p_compiler, (ast_print_statement*)p_statement);
    break;
  case AST_COMPOUND_STATEMENT:
    result = compile_compound_statement(p_compiler, (ast_compound_statement*)p_statement);
    break;
  case AST_IF_STATEMENT:
    result = compile_if_statement(p_compiler, (ast_if_statement*)p_statement);
    break;
  case AST_WHILE_STATEMENT:
    result = compile_while_statement(p_compiler, (ast_while_statement*)p_statement);
    break;
  case AST_FOR_STATEMENT:
    result = compile_for_statement(p_compiler, (ast_for_statement*)p_statement);
    break;
  case AST_CONTROL_FLOW_STATEMENT:
    result = compile_control_flow_statement(p_compiler, (ast_control_flow_statement*)p_statement);
    break;
  case AST_RETURN_STATEMENT:
    result = compile_return_statement(p_compiler, (ast_return_statement*)p_statement);
    break;
  case AST_LET_DECLARATION:
    result = compile_let_declration(p_compiler, (ast_let_declaration*)p_statement);
    break;
  case AST_FUNCTION_DECLARATION:
    result = compile_function_declaration(p_compiler, (ast_function_declaration*)p_statement);
    break;
  case AST_EOF_STATEMENT:
    result = compile_eof_statement(p_compiler, (ast_eof_statement*)p_statement);
    break;
  default:
    CRASH_MSG(false, "unimplemented statement.");
    result = false;
  }
  register_allocator_reset_temps(regalloc, regalloc->local_top);
  return result;
}

static bool compile_expression(compiler* p_compiler,
                               ast_expression* p_expression,
                               _register p_dest,
                               uint32_t p_requested_count,
                               expression_result* p_out) {
  ASSERT_MSG(p_expression->node.node_type >= AST_RANGE_EXPRESSION_BEGIN &&
                 p_expression->node.node_type <= AST_RANGE_EXPRESSION_END,
             "invalid expression.");
  register_allocator* regalloc = &current_context(p_compiler)->register_allocator;
  const uint32_t checkpoint = regalloc->temp_top;
  bool result = false;
  switch (p_expression->node.node_type) {
  case AST_IDENTIFIER_EXPRESSION:
    result = compile_identifier(p_compiler, (ast_identifier_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_NUMBER_EXPRESSION:
    result =
        compile_number_expression(p_compiler, (ast_number_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_STRING_EXPRESSION:
    result =
        compile_string_expression(p_compiler, (ast_string_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_PREFIX_UNARY_EXPRESSION:
    result = compile_prefix_unary_expression(
        p_compiler, (ast_prefix_unary_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_INFIX_BINARY_EXPRESSION:
    result = compile_infix_binary_expression(
        p_compiler, (ast_infix_binary_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_POSTFIX_UNARY_EXPRESSION:
    result = compile_postfix_unary_expression(
        p_compiler, (ast_postfix_unary_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_CALL_EXPRESSION:
    result = compile_call_expression(p_compiler, (ast_call_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_ARRAY_EXPRESSION:
    result =
        compile_array_expression(p_compiler, (ast_array_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_SUBSCRIPT_EXPRESSION:
    result = compile_subscript_expression(
        p_compiler, (ast_subscript_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_ASSIGN_EXPRESSION:
    result =
        compile_assign_expression(p_compiler, (ast_assign_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_BOOLEAN_EXPRESSION:
    result =
        compile_boolean_expression(p_compiler, (ast_boolean_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_NULL_EXPRESSION:
    result = compile_null_expression(p_compiler, (ast_null_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  case AST_FUNCTION_EXPRESSION:
    result = compile_function_expression(
        p_compiler, (ast_function_expression*)p_expression, p_dest, p_requested_count, p_out);
    break;
  default: {
    CRASH_MSG(false, "unimplemented expression.");
  }
  }
  register_allocator_reset_temps(regalloc, checkpoint);
  return result;
}

static bool materialize_value(compiler* p_compiler, _register p_dest, location p_value, ast_node* p_author) {
  opcode op;
  opcode op_long;
  switch (p_value.flags) {
  case LOCATION_KIND_REGISTER:
    op = OP_MOVE;
    op_long = OP_MOVE_LONG;
    break;
  case LOCATION_KIND_CONSTANT:
    op = OP_LOAD_CONSTANT;
    op_long = OP_LOAD_CONSTANT_LONG;
    break;
  case LOCATION_KIND_GLOBAL:
    op = OP_LOAD_GLOBAL;
    op_long = OP_LOAD_GLOBAL_LONG;
    break;
  case LOCATION_KIND_UPVALUE:
    op = OP_LOAD_UPVALUE;
    op_long = OP_LOAD_UPVALUE_LONG;
    break;
  default:
    CRASH_MSG(false, "unimplemented rhs location.");
    break;
  }
  if (p_dest.index > aprime_MAX || p_value.index > bprime_MAX) {
    if (!emit_word2(p_compiler, encode_OPPABCQ(op_long, false, p_dest.index, p_value.index, 0, 0), p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  } else {
    if (!emit_word(p_compiler, encode_oppabprime(op, false, p_dest.index, p_value.index), p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  }
  return true;
}

static bool write_local(compiler* p_compiler, _register p_local, expression_result p_value, ast_node* p_author) {
  ASSERT_MSG(p_value.count == 1, "write local only accepts one value.");
  return materialize_value(p_compiler, p_local, p_value.value, p_author);
}

static bool materialize_into(compiler* p_compiler, location* p_location, _register p_dest, ast_node* p_author) {
  if (p_location->flags == LOCATION_KIND_REGISTER && p_location->index == p_dest.index) {
    return true;
  }
  if (!materialize_value(p_compiler, p_dest, *p_location, p_author)) {
    return false;
  }
  p_location->index = p_dest.index;
  p_location->flags = LOCATION_KIND_REGISTER;
  p_location->errors = LOCATION_OK;
  return true;
}

static bool
materialize_into_if_not_register(compiler* p_compiler, location* p_location, _register p_dest, ast_node* p_author) {
  if (p_location->flags == LOCATION_KIND_REGISTER) {
    return true;
  }
  if (!materialize_value(p_compiler, p_dest, *p_location, p_author)) {
    return false;
  }
  p_location->index = p_dest.index;
  p_location->flags = LOCATION_KIND_REGISTER;
  p_location->errors = LOCATION_OK;
  return true;
}

static bool materialize_if_not_register(compiler* p_compiler, location* p_location, ast_node* p_author) {
  if (p_location->flags == LOCATION_KIND_REGISTER) {
    return true;
  }
  _register temp;
  if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &temp)) {
    report_oom(p_compiler, p_author);
    return false;
  }
  if (!materialize_value(p_compiler, temp, *p_location, p_author)) {
    return false;
  }
  p_location->index = temp.index;
  p_location->flags = LOCATION_KIND_REGISTER;
  p_location->errors = LOCATION_OK;
  return true;
}

static bool materialize_into_if_not_common(
    compiler* p_compiler, bool* p_is_constant, location* p_location, _register p_dest, ast_node* p_author) {
  *p_is_constant = false;
  switch (p_location->flags) {
  case LOCATION_KIND_CONSTANT:
    *p_is_constant = true;
    break;
  case LOCATION_KIND_REGISTER:
    break;
  default: {
    if (!materialize_value(p_compiler, p_dest, *p_location, p_author)) {
      return false;
    }
    p_location->index = p_dest.index;
    p_location->flags = LOCATION_KIND_REGISTER;
    p_location->errors = LOCATION_OK;
    break;
  }
  }
  return true;
}

static bool
materialize_if_not_common(compiler* p_compiler, bool* p_is_constant, location* p_location, ast_node* p_author) {
  *p_is_constant = false;
  switch (p_location->flags) {
  case LOCATION_KIND_CONSTANT:
    *p_is_constant = true;
    break;
  case LOCATION_KIND_REGISTER:
    break;
  default: {
    _register temp;
    if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &temp)) {
      report_oom(p_compiler, p_author);
      return false;
    }
    if (!materialize_value(p_compiler, temp, *p_location, p_author)) {
      return false;
    }
    p_location->index = temp.index;
    p_location->flags = LOCATION_KIND_REGISTER;
    p_location->errors = LOCATION_OK;
    break;
  }
  }
  return true;
}

static bool write_global(compiler* p_compiler, global_id p_global, expression_result p_value, ast_node* p_author) {
  ASSERT_MSG(p_value.count == 1, "write global only accepts one value.");
  bool is_constant = false;
  global glob = p_compiler->globals_store->global_descriptors.data[p_global.index];
  if (!materialize_if_not_common(p_compiler, &is_constant, &p_value.value, p_author)) {
    return false;
  }
  if (p_global.index > aprime_MAX || p_value.value.index > bprime_MAX) {
    if (!emit_word2(p_compiler,
                    encode_OPPABCQ(OP_STORE_GLOBAL_LONG, is_constant, glob.index, p_value.value.index, 0, 0),
                    p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  } else {
    if (!emit_word(
            p_compiler, encode_oppabprime(OP_STORE_GLOBAL, is_constant, glob.index, p_value.value.index), p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  }
  return true;
}

static bool write_upvalue(compiler* p_compiler, upvalue p_upvalue, expression_result p_value, ast_node* p_author) {
  ASSERT_MSG(p_value.count == 1, "write upvalue only accepts one value.");
  bool is_constant = false;
  if (!materialize_if_not_common(p_compiler, &is_constant, &p_value.value, p_author)) {
    return false;
  }
  if (p_upvalue.index > aprime_MAX || p_value.value.index > bprime_MAX) {
    if (!emit_word2(p_compiler,
                    encode_OPPABCQ(OP_STORE_UPVALUE_LONG, is_constant, p_upvalue.index, p_value.value.index, 0, 0),
                    p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  } else {
    if (!emit_word(p_compiler,
                   encode_oppabprime(OP_STORE_UPVALUE, is_constant, p_upvalue.index, p_value.value.index),
                   p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  }
  return true;
}

static global add_global(compiler* p_compiler, variable_declaration p_declaration, ast_node* p_author) {
  allocators* alloc = p_compiler->alloc;
  global index = globals_store_add(p_compiler->globals_store,
                                   p_declaration.identifier,
                                   (p_declaration.flags & VARIABLE_DECLARATION_FLAGS_MUTABLE) != 0);
  if (!IS_GLOBAL_VALID(index)) {
    if (index.errors == GLOBAL_ALLOCATION_FAILED) {
      report_oom(p_compiler, p_author);
      return index;
    } else if (index.errors == GLOBAL_OVERFLOW) {
      string note = asprint(alloc, "limit is: %u", GLOBAL_MAX);
      error_at_noted(p_compiler,
                     p_author,
                     ok_create_string_view("too many identifiers.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                     ok_create_string_view_from_string(note));
      string_deinit(&note, alloc);
    }
  }
  return index;
}

static bool define_local(compiler* p_compiler, location p_local, expression_result p_value, ast_node* p_author) {
  compile_context* ctx = current_context(p_compiler);
  _register* local = &ctx->register_allocator.registers.data[p_local.index];
  local->flags &= ~REGISTER_FLAG_UNINITIALIZED;
  if (p_value.value.flags == LOCATION_KIND_REGISTER && p_value.value.index == local->index) {
    return true;
  }
  return write_local(p_compiler, *local, p_value, p_author);
}

static bool define_global(compiler* p_compiler, location p_global, expression_result p_value, ast_node* p_author) {
  return write_global(p_compiler, (global){p_global.index, GLOBAL_FLAG_NONE, GLOBAL_OK}, p_value, p_author);
}

static _register* resolve_local(compile_context* p_context, ok_string_view p_identifier, scope** p_owning) {
  uint16_t* sindex = NULL;
  uint32_t depth = p_context->scopes.count;
  while (sindex == NULL && depth != 0) {
    scope* scp = &p_context->scopes.data[--depth];
    sindex = scope_registers_get(&scp->registers_table, p_identifier);
    // TODO: report that we skipped if we couldn't resolve other local with same name.
    if (sindex != NULL &&
        (p_context->register_allocator.registers.data[*sindex].flags & REGISTER_FLAG_UNINITIALIZED) != 0) {
      // let x; { let x = x; /* skip the inner */ }
      sindex = NULL;
    }
  }
  if (sindex == NULL) {
    return NULL;
  }
  *p_owning = &p_context->scopes.data[depth];
  return &p_context->register_allocator.registers.data[*sindex];
}

static location declare_variable(compiler* p_compiler, const variable_declaration p_declration, ast_node* p_node) {
  if ((p_declration.flags & VARIABLE_DECLARATION_FLAGS_GLOBAL) == 0) {
    _register local = add_local(p_compiler, p_declration, p_node);
    return (location){local.index, LOCATION_KIND_REGISTER, IS_REGISTER_VALID(local) ? LOCATION_OK : LOCATION_INVALID};
  }
  global glob = add_global(p_compiler, p_declration, p_node);
  return (location){glob.index, LOCATION_KIND_GLOBAL, IS_GLOBAL_VALID(glob) ? LOCATION_OK : LOCATION_INVALID};
}

static bool define_variable(compiler* p_compiler, location p_variable, expression_result p_value, ast_node* p_author) {
  if (p_variable.flags == LOCATION_KIND_REGISTER) {
    return define_local(p_compiler, p_variable, p_value, p_author);
  }
  ASSERT(p_variable.flags == LOCATION_KIND_GLOBAL);
  return define_global(p_compiler, p_variable, p_value, p_author);
}

static bool register_for_location(compiler* p_compiler, location p_location, _register* p_dest) {
  if (p_location.flags == LOCATION_KIND_REGISTER) {
    *p_dest = (_register){p_location.index, REGISTER_FLAG_NONE, REGISTER_OK};
    return true;
  }
  return register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, p_dest);
}

static variable_declaration_flags_t variable_declaration_flags_from_modifiers(ast_declaration_modifiers_t p_declmods,
                                                                              ast_binding_modifiers_t p_bindmods) {
  return ((p_declmods & DECLARATION_GLOB) != 0 ? VARIABLE_DECLARATION_FLAGS_GLOBAL : VARIABLE_DECLRATION_FLAGS_NONE) |
         ((p_bindmods & BINDING_MUT) != 0 ? VARIABLE_DECLARATION_FLAGS_MUTABLE : VARIABLE_DECLRATION_FLAGS_NONE);
}

static bool compile_let_declration(compiler* p_compiler, ast_let_declaration* p_let) {
  ok_string_view name = ast_identifier_expression_get_value((ast_identifier_expression*)p_let->binding->lvalue);
  variable_declaration vardecl = {
      .identifier = name,
      .flags = variable_declaration_flags_from_modifiers(p_let->declaration.modifiers, p_let->binding->modifiers)};
  location variable = declare_variable(p_compiler, vardecl, (ast_node*)p_let);
  if (variable.errors != LOCATION_OK) {
    return false;
  }
  expression_result value;
  _register dest;
  if (!register_for_location(p_compiler, variable, &dest)) {
    report_oom(p_compiler, (ast_node*)p_let);
    return false;
  }
  if (!compile_expression(p_compiler, p_let->value, dest, 1, &value)) {
    return false;
  }
  return define_variable(p_compiler, variable, value, (ast_node*)p_let);
}

static bool compile_function_declaration(compiler* p_compiler, ast_function_declaration* p_fu) {
  ok_string_view name = ast_identifier_expression_get_value((ast_identifier_expression*)p_fu->binding->lvalue);
  variable_declaration vardecl = {
      .identifier = name,
      .flags = variable_declaration_flags_from_modifiers(p_fu->declaration.modifiers, p_fu->binding->modifiers)};
  location variable = declare_variable(p_compiler, vardecl, (ast_node*)p_fu);
  if (variable.errors != LOCATION_OK) {
    return false;
  }
  expression_result value;
  _register dest;
  if (!register_for_location(p_compiler, variable, &dest)) {
    report_oom(p_compiler, (ast_node*)p_fu);
    return false;
  }
  if (!compile_function_impl(
          p_compiler, name, FUNCTION_FUNCTION, p_fu->parameters, p_fu->body, dest, &value, (ast_node*)p_fu)) {
    return false;
  }
  return define_variable(p_compiler, variable, value, (ast_node*)p_fu);
}

static bool compile_expression_statement(compiler* p_compiler, ast_expression_statement* p_expression_statement) {
  expression_result value;
  _register devnull;
  register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &devnull);
  devnull.flags |= REGISTER_FLAG_DEVNULL;
  return compile_expression(p_compiler, p_expression_statement->expression, devnull, 0, &value);
}

static bool
store_global(compiler* p_compiler, location p_global_location, expression_result p_value, ast_node* p_author) {
  const global_id glob = p_compiler->globals_store->global_descriptors.data[p_global_location.index];
  if ((glob.flags & GLOBAL_FLAG_MUTABLE) == 0) {
    // TODO abstract
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view(
                       "attempting to mutate an immutable global variable.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view("did you forget to declare it 'mut'?", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }
  return write_global(p_compiler, glob, p_value, p_author);
}

static bool
store_local(compiler* p_compiler, location p_local_location, expression_result p_value, ast_node* p_author) {
  _register local = current_context(p_compiler)->register_allocator.registers.data[p_local_location.index];
  if ((local.flags & REGISTER_FLAG_MUTABLE) == 0) {
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view(
                       "attempting to mutate an immutable local variable.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view("did you forget to declare it 'mut'?", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }
  return write_local(p_compiler, local, p_value, p_author);
}

static upvalue add_upvalue(compiler* p_compiler, compile_context* p_ctx, upvalue p_upvalue, ast_node* p_author) {
  allocators* alloc = p_compiler->alloc;
  for (uint32_t i = 0; i < p_ctx->upvalues.count; ++i) {
    upvalue up = p_ctx->upvalues.data[i];
    if (up.index == p_upvalue.index && up.flags == p_upvalue.flags) {
      p_upvalue.index = (ok_index)i;
      p_upvalue.errors = UPVALUE_OK;
      return p_upvalue;
    }
  }
  if (p_ctx->upvalues.count >= UPVALUES_MAX) {
    p_upvalue.errors = UPVALUE_OVERFLOW;
    string note = asprint(alloc, "limit is: %d.", UPVALUES_MAX);
    error_at_noted(
        p_compiler,
        p_author,
        ok_create_string_view("too many upvalues in a single function.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
        ok_create_string_view_from_string(note));
    string_deinit(&note, alloc);
    return p_upvalue;
  }
  if (!upvalues_append(&p_ctx->upvalues, p_upvalue)) {
    p_upvalue.errors = UPVALUE_ALLOCATION_FAILED;
    report_oom(p_compiler, p_author);
    return p_upvalue;
  }
  p_upvalue.index = (ok_index)(p_ctx->upvalues.count - 1);
  p_upvalue.errors = UPVALUE_OK;
  return p_upvalue;
}

static upvalue
resolve_upvalue(compiler* p_compiler, uint32_t p_context_index, ok_string_view p_identifier, ast_node* p_author) {
  const uint32_t contexts = p_compiler->contexts.count;
  upvalue u = {0, UPVALUE_FLAG_LOCAL, UPVALUE_OK};
  if (contexts < p_context_index + 2) {
    u.errors = UPVALUE_UNDEFINED;
    return u;
  }

  compile_context* current = &p_compiler->contexts.data[contexts - p_context_index - 1];
  compile_context* up = &p_compiler->contexts.data[contexts - p_context_index - 2];
  scope* scp;
  _register* local_reg = resolve_local(up, p_identifier, &scp);
  if (local_reg != NULL) {
    local_reg->flags |= REGISTER_FLAG_CAPTURED;
    u.index = local_reg->index;
    u.flags = UPVALUE_FLAG_LOCAL;
    scp->captures_any = true;

    if ((local_reg->flags & REGISTER_FLAG_MUTABLE) != 0) {
      u.flags |= UPVALUE_FLAG_MUTABLE;
    }
    return add_upvalue(p_compiler, current, u, p_author);
  }
  u = resolve_upvalue(p_compiler, p_context_index + 1, p_identifier, p_author);
  if (u.errors != UPVALUE_UNDEFINED) {
    u.flags = (u.flags & UPVALUE_FLAG_MUTABLE) != 0 ? UPVALUE_FLAG_MUTABLE | UPVALUE_FLAG_UP : UPVALUE_FLAG_UP;
    return add_upvalue(p_compiler, current, u, p_author);
  }
  return u;
}

static bool store_upvalue(compiler* p_compiler, location p_upvalue, expression_result p_value, ast_node* p_author) {
  upvalue up = current_context(p_compiler)->upvalues.data[p_upvalue.index];
  if ((up.flags & UPVALUE_FLAG_MUTABLE) == 0) {
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view(
                       "attempting to mutate an immutable upvalue variable.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view("did you forget to declare it 'mut'?", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }
  return write_upvalue(
      p_compiler, (upvalue){.index = p_upvalue.index, .flags = up.flags, .errors = UPVALUE_OK}, p_value, p_author);
}

static location resolve_variable(compiler* p_compiler, const ok_string_view p_identifier, ast_node* p_author) {
  allocators* alloc = p_compiler->alloc;
  location invalid = {0, LOCATION_KIND_INVALID, LOCATION_INVALID};
  {
    scope* scp;
    _register* local = resolve_local(current_context(p_compiler), p_identifier, &scp);

    if (local != NULL) {
      return (location){local->index, LOCATION_KIND_REGISTER, LOCATION_OK};
    }
  }

  {
    upvalue up = resolve_upvalue(p_compiler, 0, p_identifier, p_author);
    if (up.errors == UPVALUE_OK) {
      return (location){up.index, LOCATION_KIND_UPVALUE, LOCATION_OK};
    }
    if (up.errors != UPVALUE_UNDEFINED) {
      return invalid;
    }
  }

  {
    const global glob = globals_store_get(p_compiler->globals_store, p_identifier);
    if (IS_GLOBAL_VALID(glob)) {
      return (location){glob.index, LOCATION_KIND_GLOBAL, LOCATION_OK};
    }
  }
  string message =
      asprint(alloc, "undefined variable: %.*s", ok_string_view_get_length(&p_identifier), p_identifier.chars);
  error_at(p_compiler, p_author, ok_create_string_view_from_string(message));
  string_deinit(&message, alloc);
  return invalid;
}

static subscript resolve_subscript(compiler* p_compiler, ast_subscript_expression* p_subscript) {
  compile_context* context = current_context(p_compiler);
  _register subscriptable, index;
  if (!register_allocator_allocate_temp(&context->register_allocator, &subscriptable) ||
      !register_allocator_allocate_temp(&context->register_allocator, &index)) {
    report_oom(p_compiler, (ast_node*)p_subscript);
    goto fail;
  }
  expression_result subscriptable_result, index_result;
  if (!compile_expression(p_compiler, p_subscript->subscriptable, subscriptable, 1, &subscriptable_result)) {
    goto fail;
  }
  if (!materialize_into(p_compiler, &subscriptable_result.value, subscriptable, (ast_node*)p_subscript)) {
    goto fail;
  }
  if (!compile_expression(p_compiler, p_subscript->index, index, 1, &index_result)) {
    goto fail;
  }
  // TODO: inertness based elision
  if (!materialize_into(p_compiler, &index_result.value, index, (ast_node*)p_subscript)) {
    goto fail;
  }
  return (subscript){subscriptable_result.value, index_result.value};
fail:
  return (subscript){.base.errors = LOCATION_INVALID};
}

static lvalue resolve_lvalue(compiler* p_compiler, ast_expression* p_lvalue_expr) {
  switch (p_lvalue_expr->node.node_type) {
  case AST_IDENTIFIER_EXPRESSION: {
    ast_identifier_expression* ident = (ast_identifier_expression*)p_lvalue_expr;
    location var = resolve_variable(p_compiler, ast_identifier_expression_get_value(ident), (ast_node*)p_lvalue_expr);
    if (var.errors != LOCATION_OK) {
      break;
    }
    return (lvalue){LVALUE_VARIABLE, {var}};
  }
  case AST_SUBSCRIPT_EXPRESSION: {
    subscript sub = resolve_subscript(p_compiler, (ast_subscript_expression*)p_lvalue_expr);
    if (sub.base.errors != LOCATION_OK) {
      break;
    }
    return (lvalue){LVALUE_SUBSCRIPT, .loc.subscript = sub};
  }
  default:
    error_at(p_compiler,
             (ast_node*)p_lvalue_expr,
             ok_create_string_view("invalid lvalue.", OK_CSTRING_VIEW_CALCULATE_LENGTH, true));
  }
  return (lvalue){.kind = LVALUE_INVALID};
}

static bool store_variable(compiler* p_compiler, location p_variable, expression_result p_value, ast_node* p_author) {
  switch (p_variable.flags) {
  case LOCATION_KIND_REGISTER:
    return store_local(p_compiler, p_variable, p_value, p_author);
  case LOCATION_KIND_UPVALUE:
    return store_upvalue(p_compiler, p_variable, p_value, p_author);
  case LOCATION_KIND_GLOBAL:
    return store_global(p_compiler, p_variable, p_value, p_author);
  default:
    CRASH_MSG(false, "invalid variable location.");
  }
  return false;
}

static bool
store_subscript(compiler* p_compiler, subscript p_subscript, expression_result p_value, ast_node* p_author) {
  bool is_index_constant = false;
  bool is_rhs_constant = false;

  if (!materialize_if_not_register(p_compiler, &p_subscript.base, p_author)) {
    return false;
  }
  if (!materialize_if_not_common(p_compiler, &is_index_constant, &p_subscript.index, p_author) ||
      !materialize_if_not_common(p_compiler, &is_rhs_constant, &p_value.value, p_author)) {
    return false;
  }
  bool is_long = p_subscript.base.index > a_MAX || p_subscript.index.index > b_MAX || p_value.value.index > c_MAX;

  if (is_long) {
    goto emit_long;
  } else {
    if (!materialize_if_not_register(p_compiler, &p_value.value, p_author)) {
      return false;
    }
    if (p_value.value.index > c_MAX) {
      goto emit_long;
    }
  }
  if (!emit_word(
          p_compiler,
          encode_oppabc(
              OP_INDEX_SET, is_index_constant, p_subscript.base.index, p_subscript.index.index, p_value.value.index),
          p_author)) {
    return false;
  }
  return true;
emit_long:
  if (!emit_word2(p_compiler,
                  encode_OPPABCQ(OP_INDEX_SET,
                                 is_index_constant,
                                 p_subscript.base.index,
                                 p_subscript.index.index,
                                 p_value.value.index,
                                 is_rhs_constant),
                  p_author)) {
    return false;
  }
  return true;
}

static bool store_lvalue(compiler* p_compiler, lvalue p_lvalue, expression_result p_value, ast_node* p_author) {
  switch (p_lvalue.kind) {
  case LVALUE_VARIABLE: {
    return store_variable(p_compiler, p_lvalue.loc.variable, p_value, p_author);
  }
  case LVALUE_INVALID: {
    ASSERT_MSG(false, "invalid lvalue.");
    return false;
  }
  case LVALUE_SUBSCRIPT: {
    return store_subscript(p_compiler, p_lvalue.loc.subscript, p_value, p_author);
  }
  default:
    CRASH_MSG(false, "unimplemented lvalue.");
  }
  return false;
}

static bool compile_identifier(compiler* p_compiler,
                               ast_identifier_expression* p_identifier,
                               _register p_dest,
                               uint32_t p_requested_count,
                               expression_result* p_out) {
  (void)p_dest;
  ASSERT_MSG(p_requested_count <= 1, "invalid requested count to compile_identifier.");
  if (p_requested_count == 0) {
    return true;
  }

  ok_string_view ident_str = ast_identifier_expression_get_value(p_identifier);
  location loc = resolve_variable(p_compiler, ident_str, (ast_node*)p_identifier);
  if (loc.errors != LOCATION_OK) {
    return false;
  }
  p_out->type = EXPRESSION_VALUE | EXPRESSION_LVALUE;
  p_out->lvalue = (lvalue){LVALUE_VARIABLE, {loc}};
  p_out->value = loc;
  p_out->count = 1;
  return true;
}

bool compile_eof_statement(compiler* p_compiler, ast_eof_statement* p_eof) {
  (void)p_compiler;
  (void)p_eof;
  return true;
}

bool compile_print_statement(compiler* p_compiler, ast_print_statement* p_print) {
  expression_result result;
  _register dest;
  if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &dest)) {
    report_oom(p_compiler, (ast_node*)p_print);
    return false;
  }

  if (compile_expression(p_compiler, p_print->expression, dest, 1, &result)) {
    bool is_constant = false;
    if (!materialize_if_not_common(p_compiler, &is_constant, &result.value, (ast_node*)p_print)) {
      return false;
    }
    if (!emit_word(p_compiler, encode_oppA(OP_PRINT, is_constant, result.value.index), (ast_node*)p_print)) {
      return false;
    }
    return true;
  }
  return false;
}

bool compile_compound_statement(compiler* p_compiler, ast_compound_statement* p_compound) {
  if (!begin_scope(p_compiler, (ast_node*)p_compound)) {
    return false;
  }
  bool status = true;
  for (uint32_t i = 0; i < p_compound->statements.count; ++i) {
    if (!compile_statement(p_compiler, p_compound->statements.data[i])) {
      status = false;
      break;
    }
  }
  if (!end_scope(p_compiler, (ast_node*)p_compound)) {
    return false;
  }
  return status;
}

#define JUMP_MAX UINT16_MAX

static bool emit_incomplete_jump(compiler* p_compiler, opcode p_op, uint32_t* p_out, ast_node* p_author) {
  *p_out = current_chunk(p_compiler)->code.count;
  if (!emit_word(p_compiler, encode_oppA(p_op, false, 0), p_author)) {
    report_oom(p_compiler, p_author);
    return false;
  }
  return true;
}

static bool emit_loop(compiler* p_compiler, const uint32_t p_loop_start, ast_node* p_author) {
  chunk* chunk = current_chunk(p_compiler);
  const uint32_t loop_length = (chunk->code.count + 1) - p_loop_start;
  if (loop_length > JUMP_MAX) {
    string note = asprint(p_compiler->alloc, "limit is: %d words.", JUMP_MAX);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("loop too wide.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, p_compiler->alloc);
    return false;
  }
  return emit_word(p_compiler, encode_oppA(OP_LOOP, false, loop_length), p_author);
}

static bool emit_incomplete_jump_if(
    compiler* p_compiler, bool p_truthy, _register p_condition, uint32_t* p_out, ast_node* p_author) {
  *p_out = current_chunk(p_compiler)->code.count;
  if (!emit_word2(p_compiler, encode_OPPABCQ(OP_JUMP_IF, p_truthy, 0, p_condition.index, 0, 0), p_author)) {
    report_oom(p_compiler, p_author);
    return false;
  }
  return true;
}

static bool emit_incomplete_jump_if_set(
    compiler* p_compiler, bool p_truthy, _register p_condition, uint32_t* p_out, ast_node* p_author) {
  *p_out = current_chunk(p_compiler)->code.count;
  if (!emit_word2(p_compiler, encode_OPPABCQ(OP_JUMP_IF_SET, p_truthy, 0, p_condition.index, 0, 0), p_author)) {
    report_oom(p_compiler, p_author);
    return false;
  }
  return true;
}

static bool
patch_jump(compiler* p_compiler, bool p_is_loop, uint32_t p_jump_instruction, uint32_t p_jump_end, ast_node* p_author) {
  const uint32_t jmp = p_is_loop ? (p_jump_instruction + 1) - p_jump_end : p_jump_end - (p_jump_instruction + 1);
  if (jmp > JUMP_MAX) {
    string note = asprint(p_compiler->alloc, "limit is: %d words.", JUMP_MAX);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("jump too wide.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, p_compiler->alloc);
    return false;
  }
  word* jump = current_chunk(p_compiler)->code.data + p_jump_instruction;
  opcode op = op_of(*jump);
  bool p = p_of(*jump);
  *jump = encode_oppA(op, p, jmp);
  return true;
}

static bool patch_jump_if(
    compiler* p_compiler, bool p_is_loop, uint32_t p_jump_instruction, uint32_t p_jump_end, ast_node* p_author) {
  const uint32_t jmp = p_is_loop ? (p_jump_instruction + 2) - p_jump_end : p_jump_end - (p_jump_instruction + 2);
  if (jmp > JUMP_MAX) {
    string note = asprint(p_compiler->alloc, "limit is: %d words.", JUMP_MAX);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("jump too wide.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, p_compiler->alloc);
    return false;
  }
  word* words = current_chunk(p_compiler)->code.data + p_jump_instruction;
  word2 joined = ((word2)words[0]) | ((word2)words[1] << 32u);
  const opcode op = op_of(words[0]);
  const bool p = p_of(words[0]);
  const uint16_t B = B_of(joined);
  const uint16_t C = C_of(joined);
  const bool q = q_of(joined);
  word2 patched = encode_OPPABCQ(op, p, jmp, B, C, q);
  words[0] = (word)(patched & UINT64_C(0xffffffff));
  words[1] = (word)(patched >> 32u);
  return true;
}

static bool patch_jump_if_set(compiler* p_compiler,
                              bool p_is_loop,
                              uint32_t p_jump_instruction,
                              uint32_t p_jump_end,
                              _register p_target,
                              ast_node* p_author) {
  const uint32_t jmp = p_is_loop ? (p_jump_instruction + 2) - p_jump_end : p_jump_end - (p_jump_instruction + 2);
  if (jmp > JUMP_MAX) {
    string note = asprint(p_compiler->alloc, "limit is: %d words.", JUMP_MAX);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("jump too wide.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, p_compiler->alloc);
    return false;
  }
  word* words = current_chunk(p_compiler)->code.data + p_jump_instruction;
  word2 joined = ((word2)words[0]) | ((word2)words[1] << 32u);
  const opcode op = op_of(words[0]);
  const bool p = p_of(words[0]);
  const uint16_t B = B_of(joined);
  // const uint16_t C = C_of(joined);
  const bool q = q_of(joined);
  word2 patched = encode_OPPABCQ(op, p, jmp, B, p_target.index, q);
  words[0] = (word)(patched & UINT64_C(0xffffffff));
  words[1] = (word)(patched >> 32u);
  return true;
}

bool compile_if_statement(compiler* p_compiler, ast_if_statement* p_if) {
  expression_result condition;
  _register condition_register;
  if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &condition_register)) {
    report_oom(p_compiler, (ast_node*)p_if);
    return false;
  }
  if (!compile_expression(p_compiler, p_if->condition, condition_register, 1, &condition)) {
    return false;
  }
  if (!materialize_into_if_not_register(p_compiler, &condition.value, condition_register, (ast_node*)p_if)) {
    return false;
  }
  condition_register.errors = REGISTER_OK;
  condition_register.index = condition.value.index;
  condition_register.flags = REGISTER_FLAG_NONE; // for all that it matters this is a temp

  uint32_t cons_jump;
  if (!emit_incomplete_jump_if(p_compiler, false, condition_register, &cons_jump, (ast_node*)p_if)) {
    return false;
  }

  if (!compile_statement(p_compiler, p_if->consequence)) {
    return false;
  }

  chunk* chunk = current_chunk(p_compiler);
  uint32_t alt_jump;
  if (!emit_incomplete_jump(p_compiler, OP_JUMP, &alt_jump, (ast_node*)p_if)) {
    return false;
  }

  if (!patch_jump_if(p_compiler, false, cons_jump, chunk->code.count, (ast_node*)p_if)) {
    return false;
  }

  if (p_if->alternative != NULL) {
    if (!compile_statement(p_compiler, p_if->alternative)) {
      return false;
    }
  }
  return patch_jump(p_compiler, false, alt_jump, chunk->code.count, (ast_node*)p_if);
}

static bool patch_loop_context(compiler* p_compiler, loop_context* p_ctx, ast_node* p_author) {
  for (uint32_t i = 0; i < p_ctx->breaks.count; ++i) {
    if (!patch_jump(p_compiler, false, p_ctx->breaks.data[i], p_ctx->break_target, p_author)) {
      return false;
    }
  }
  for (uint32_t i = 0; i < p_ctx->continues.count; ++i) {
    uint32_t cont = p_ctx->continues.data[i];
    if (!patch_jump(p_compiler, !p_ctx->continue_forward, cont, p_ctx->continue_target, p_author)) {
      return false;
    }
  }
  scope* scp = &current_context(p_compiler)->scopes.data[p_ctx->scope_depth];
  return cleanup_scope(p_compiler, scp, p_author);
}

bool compile_while_statement(compiler* p_compiler, ast_while_statement* p_while) {
  allocators* alloc = p_compiler->alloc;
  compile_context* ctx = current_context(p_compiler);
  {
    loop_context lctx;
    loop_context_init(&lctx, alloc);
    if (!loop_stack_append(&ctx->loop_stack, lctx)) {
      report_oom(p_compiler, (ast_node*)p_while);
      loop_context_deinit(&lctx, alloc);
      return false;
    }
  }

#define CTX ctx->loop_stack.data[ctx->loop_stack.count - 1]
  CTX.scope_depth = ctx->scopes.count - 1;
  chunk* chunk = current_chunk(p_compiler);
  const uint32_t loop_start = chunk->code.count;
  expression_result condition;
  _register condition_reg;
  if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &condition_reg)) {
    report_oom(p_compiler, (ast_node*)p_while);
    return false;
  }
  if (!compile_expression(p_compiler, p_while->condition, condition_reg, 1, &condition)) {
    return false;
  }
  if (!materialize_into_if_not_register(p_compiler, &condition.value, condition_reg, (ast_node*)p_while)) {
    return false;
  }

  condition_reg.errors = REGISTER_OK;
  condition_reg.index = condition.value.index;
  condition_reg.flags = REGISTER_FLAG_NONE;

  uint32_t exit_jmp;
  if (!emit_incomplete_jump_if(p_compiler, false, condition_reg, &exit_jmp, (ast_node*)p_while)) {
    return false;
  }

  if (!compile_statement(p_compiler, p_while->body)) {
    return false;
  }

  if (!emit_loop(p_compiler, loop_start, (ast_node*)p_while)) {
    return false;
  }

  if (!patch_jump_if(p_compiler, false, exit_jmp, current_chunk(p_compiler)->code.count, (ast_node*)p_while)) {
    return false;
  }
  CTX.continue_target = loop_start;
  CTX.break_target = chunk->code.count;
  if (!patch_loop_context(p_compiler, &CTX, (ast_node*)p_while)) {
    return false;
  }
  pop_loop_context(ctx, alloc);
#undef CTX
  return true;
}

bool compile_for_statement(compiler* p_compiler, ast_for_statement* p_for) {
  allocators* alloc = p_compiler->alloc;
  compile_context* ctx = current_context(p_compiler);
  {
    loop_context lctx;
    loop_context_init(&lctx, alloc);
    if (!loop_stack_append(&ctx->loop_stack, lctx)) {
      loop_context_deinit(&lctx, alloc);
      report_oom(p_compiler, (ast_node*)p_for);
      return false;
    }
  }
#define CTX ctx->loop_stack.data[ctx->loop_stack.count - 1]
  if (!begin_scope(p_compiler, (ast_node*)p_for)) {
    pop_loop_context(ctx, alloc);
    return false;
  }
  chunk* chunk = current_chunk(p_compiler);
  CTX.scope_depth = ctx->scopes.count - 1;
  if (p_for->initializer != NULL && !compile_statement(p_compiler, p_for->initializer)) {
    goto fail;
  }
  bool is_exit_set = false;
  uint32_t exit_jump;
  const uint32_t loop_start = chunk->code.count;
  if (p_for->condition != NULL) {
    expression_result condition;
    _register condition_reg;
    if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &condition_reg)) {
      report_oom(p_compiler, (ast_node*)p_for);
      return false;
    }
    if (!compile_expression(p_compiler, p_for->condition, condition_reg, 1, &condition)) {
      goto fail;
    }
    if (!materialize_into_if_not_register(p_compiler, &condition.value, condition_reg, (ast_node*)p_for)) {
      goto fail;
    }

    condition_reg.errors = REGISTER_OK;
    condition_reg.index = condition.value.index;
    condition_reg.flags = REGISTER_FLAG_NONE;

    if (!emit_incomplete_jump_if(p_compiler, false, condition_reg, &exit_jump, (ast_node*)p_for->condition)) {
      goto fail;
    }
    is_exit_set = true;
  }
  if (p_for->update != NULL) {
    CTX.continue_forward = true;
  }
  if (!compile_statement(p_compiler, p_for->body)) {
    goto fail;
  }

  CTX.continue_target = loop_start;
  if (p_for->update != NULL) {
    CTX.continue_target = chunk->code.count;
    expression_result result;
    _register devnull;
    if (!register_allocator_allocate_temp(&ctx->register_allocator, &devnull)) {
      return false;
    }
    devnull.flags |= REGISTER_FLAG_DEVNULL;
    if (!compile_expression(p_compiler, p_for->update, devnull, 0, &result)) {
      goto fail;
    }
  }
  if (!emit_loop(p_compiler, loop_start, (ast_node*)p_for)) {
    goto fail;
  }
  if (is_exit_set) {
    if (!patch_jump_if(p_compiler, false, exit_jump, current_chunk(p_compiler)->code.count, (ast_node*)p_for)) {
      goto fail;
    }
  }
  CTX.break_target = chunk->code.count;
  if (!patch_loop_context(p_compiler, &CTX, (ast_node*)p_for)) {
    return false;
  }
  pop_loop_context(ctx, alloc);
  ASSERT(end_scope(p_compiler, (ast_node*)p_for));
  return true;
fail:
  pop_loop_context(ctx, alloc);
  ASSERT(end_scope(p_compiler, (ast_node*)p_for));
  return false;

#undef CTX
}

bool compile_control_flow_statement(compiler* p_compiler, ast_control_flow_statement* p_control) {
  compile_context* ctx = current_context(p_compiler);
  if (ctx->loop_stack.count == 0) {
    error_at(p_compiler,
             (ast_node*)p_control,
             ok_create_string_view(
                 "illegal control flow without an enclosing loop.", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }
  loop_context* lctx = &ctx->loop_stack.data[ctx->loop_stack.count - 1];
  if (p_control->type == CONTROL_FLOW_BREAK) {
    uint32_t jmp;
    if (!emit_incomplete_jump(p_compiler, OP_JUMP, &jmp, (ast_node*)p_control)) {
      return false;
    }
    if (!uint16_array_append(&lctx->breaks, jmp)) {
      report_oom(p_compiler, (ast_node*)p_control);
      return false;
    }
  } else if (p_control->type == CONTROL_FLOW_CONTINUE) {
    uint32_t jmp;
    if (!emit_incomplete_jump(p_compiler, lctx->continue_forward ? OP_JUMP : OP_LOOP, &jmp, (ast_node*)p_control)) {
      return false;
    }
    if (!uint16_array_append(&lctx->continues, jmp)) {
      report_oom(p_compiler, (ast_node*)p_control);
      return false;
    }
  }
  return true;
}

static bool compile_return_statement(compiler* p_compiler, ast_return_statement* p_return) {
  // TODO: multiple returns when required by langauge.
  // TODO: optimize return 1 to accept operands from constants table, and then materialize inplace instead of 2
  //       instructions, since it is a really common operation (e.g. return false;).
  if (p_return->returned == NULL) {
    return emit_default_return(p_compiler, (ast_node*)p_return);
  }
  expression_result returned;
  _register dest; // TODO: cant we do this in place or this a tailcall thingy?
  if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &dest)) {
    return false;
  }
  if (!compile_expression(p_compiler, p_return->returned, dest, 1, &returned)) {
    return false;
  }
  if (!materialize_into_if_not_register(p_compiler, &returned.value, dest, (ast_node*)p_return)) {
    return false;
  }

  return emit_word(p_compiler, encode_oppA(OP_RETURN_1, false, returned.value.index), (ast_node*)p_return);
}

static bool compile_number_expression(compiler* p_compiler,
                                      ast_number_expression* p_number,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out) {
  (void)p_dest;
  ASSERT(p_requested_count <= 1);
  if (p_requested_count == 0) {
    return true;
  }

  double number = ast_number_expression_get_value(p_number);

  if (number == AST_NUMBER_EXPRESSION_PARSE_ERROR) {
    error_at(p_compiler,
             (ast_node*)p_number,
             ok_create_string_view("failed to parse number.", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }

  constant con = add_constant(p_compiler, NUMBER_AS_VALUE(number), (ast_node*)p_number);
  if (!IS_CONSTANT_VALID(con)) {
    return false;
  }

  p_out->type = EXPRESSION_VALUE;
  p_out->value = (location){con.index, LOCATION_KIND_CONSTANT, LOCATION_OK};
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->count = 1;
  return true;
}

static bool compile_string_expression(compiler* p_compiler,
                                      ast_string_expression* p_string,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out) {
  (void)p_dest;
  ASSERT(p_requested_count <= 1);
  if (p_requested_count == 0) {
    return true;
  }
  ok_string_view parsed_str = ast_string_expression_get_value(p_string);
  if (parsed_str.chars == NULL) {
    error_at(p_compiler,
             (ast_node*)p_string,
             ok_create_string_view("failed to parse string.", OK_STRING_VIEW_CALCULATE_LENGTH, true));
    return false;
  }
  allocators* alloc = p_compiler->alloc;
  object_specs s = {alloc, p_compiler->objects_store};
  object_string* object_str = create_object_string(parsed_str, &s);
  if (object_str == NULL) {
    report_oom(p_compiler, (ast_node*)p_string);
    return false;
  }
  gc_guard_up(alloc->gc, OBJECT_AS_VALUE(object_str));
  constant con = add_constant(p_compiler, OBJECT_AS_VALUE(object_str), (ast_node*)p_string);
  if (!IS_CONSTANT_VALID(con)) {
    gc_guard_down(alloc->gc);
    return false;
  }

  p_out->type = EXPRESSION_VALUE;
  p_out->value = (location){con.index, LOCATION_KIND_CONSTANT, LOCATION_OK};
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->count = 1;
  gc_guard_down(alloc->gc);
  return true;
}

static bool compile_prefix_unary_expression(compiler* p_compiler,
                                            ast_prefix_unary_expression* p_expression,
                                            _register p_dest,
                                            uint32_t p_requested_count,
                                            expression_result* p_out) {
  ASSERT(p_requested_count <= 1);
  expression_result rhs;
  if (!compile_expression(p_compiler, p_expression->right, p_dest, 1, &rhs)) {
    return false;
  }
  bool is_constant = false;
  if (!materialize_into_if_not_common(p_compiler, &is_constant, &rhs.value, p_dest, (ast_node*)p_expression)) {
    return false;
  }

  opcode op;
  opcode op_long;
  switch (p_expression->_operator) {
  case OPERATOR_PRE_MINUS:
    op = OP_NEGATE;
    op_long = OP_NEGATE_LONG;
    break;
  case OPERATOR_PRE_NOT:
  case OPERATOR_PRE_BANG:
    op = OP_NOT;
    op_long = OP_NOT_LONG;
    break;
  default:
    CRASH_MSG(false, "unimplemented prefix operator.");
  }
  if (p_dest.index > aprime_MAX || rhs.value.index > bprime_MAX) {
    if (!emit_word2(p_compiler,
                    encode_OPPABCQ(op_long, is_constant, p_dest.index, rhs.value.index, 0, 0),
                    (ast_node*)p_expression)) {
      report_oom(p_compiler, (ast_node*)p_expression);
      return false;
    }
  } else {
    if (!emit_word(
            p_compiler, encode_oppabprime(op, is_constant, p_dest.index, rhs.value.index), (ast_node*)p_expression)) {
      return false;
    }
  }

  p_out->type = EXPRESSION_VALUE;
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_out->lvalue = (lvalue){LVALUE_VARIABLE, {(location){0, LOCATION_KIND_INVALID, LOCATION_OK}}};
  p_out->count = 1;
  return true;
}

static bool compile_logical_operator(compiler* p_compiler,
                                     ast_infix_binary_expression* p_logical,
                                     _register p_dest,
                                     expression_result* p_result) {
  expression_result lhs;
  expression_result rhs;

  if (!compile_expression(p_compiler, p_logical->left, p_dest, 1, &lhs)) {
    return false;
  }
  if (!materialize_into_if_not_register(p_compiler, &lhs.value, p_dest, (ast_node*)p_logical)) {
    return false;
  }
  _register condition = {.index = lhs.value.index, .flags = REGISTER_FLAG_NONE, .errors = REGISTER_OK};

  uint32_t jmp;
  if (!emit_incomplete_jump_if_set(
          p_compiler, p_logical->_operator == OPERATOR_LOG_OR, condition, &jmp, (ast_node*)p_logical)) {
    return false;
  }
  if (!compile_expression(p_compiler, p_logical->right, p_dest, 1, &rhs)) {
    return false;
  }

  if (!materialize_into_if_not_register(p_compiler, &rhs.value, p_dest, (ast_node*)p_logical)) {
    return false;
  }

  p_result->type = EXPRESSION_VALUE;
  p_result->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_result->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_result->count = 1;
  return patch_jump_if_set(p_compiler, false, jmp, current_chunk(p_compiler)->code.count, p_dest, (ast_node*)p_logical);
}

static bool emit_binop(compiler* p_compiler,
                       opcode p_op,
                       opcode p_long_op,
                       _register p_result,
                       location p_lhs,
                       location p_rhs,
                       bool p_is_lhs_constant,
                       bool p_is_rhs_constant,
                       ast_node* p_author) {
  bool is_long = p_result.index > a_MAX || p_lhs.index > b_MAX || p_rhs.index > c_MAX;
  if (is_long) {
    if (!emit_word2(
            p_compiler,
            encode_OPPABCQ(p_long_op, p_is_rhs_constant, p_result.index, p_lhs.index, p_rhs.index, p_is_lhs_constant),
            p_author)) {
      report_oom(p_compiler, p_author);
      return false;
    }
  } else if (!emit_word(p_compiler,
                        encode_oppabc(p_op, p_is_rhs_constant, p_result.index, p_lhs.index, p_rhs.index),
                        p_author)) {
    report_oom(p_compiler, p_author);
    return false;
  }
  return true;
}

static bool compile_binary_value_operator(compiler* p_compiler,
                                          ast_infix_binary_expression* p_binexpr,
                                          _register p_dest,
                                          expression_result* p_result) {
  expression_result lhs;
  expression_result rhs;
  _register rhs_dest;
  register_allocator* regalloc = &current_context(p_compiler)->register_allocator;

  if (!compile_expression(p_compiler, p_binexpr->left, p_dest, 1, &lhs)) {
    return false;
  }

  if (!register_allocator_allocate_temp(regalloc, &rhs_dest)) {
    report_oom(p_compiler, (ast_node*)p_binexpr);
    return false;
  }

  if (!compile_expression(p_compiler, p_binexpr->right, rhs_dest, 1, &rhs)) {
    return false;
  }

  bool is_long = p_dest.index > a_MAX || lhs.value.index > b_MAX || rhs.value.index > c_MAX;
  bool is_lhs_constant = false;
  bool is_rhs_constant = false;

  // conditional materialization based on dest opcode to allow for more optimized emission
  if (is_long) {
    if (!materialize_into_if_not_common(p_compiler, &is_lhs_constant, &lhs.value, p_dest, (ast_node*)p_binexpr)) {
      return false;
    }
  } else {
    if (!materialize_into_if_not_register(p_compiler, &lhs.value, p_dest, (ast_node*)p_binexpr)) {
      return false;
    }
  }
  if (!materialize_into_if_not_common(p_compiler, &is_rhs_constant, &rhs.value, rhs_dest, (ast_node*)p_binexpr)) {
    return false;
  }

  bool result = false;
  switch (p_binexpr->_operator) {
  case OPERATOR_BIN_PLUS: {
    result = emit_binop(p_compiler,
                        OP_ADD,
                        OP_ADD_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);
    break;
  }
  case OPERATOR_BIN_MINUS: {
    result = emit_binop(p_compiler,
                        OP_SUBTRACT,
                        OP_SUBTRACT_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_ASTERISK: {
    result = emit_binop(p_compiler,
                        OP_MULTIPLY,
                        OP_MULTIPLY_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_SLASH: {
    result = emit_binop(p_compiler,
                        OP_DIVIDE,
                        OP_DIVIDE_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_EQUALS: {
    result = emit_binop(p_compiler,
                        OP_EQUALS,
                        OP_EQUALS_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_BANG_EQUAL: {
    result = emit_binop(p_compiler,
                        OP_NOT_EQUAL,
                        OP_NOT_EQUAL_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_LESS: {
    result = emit_binop(p_compiler,
                        OP_LESS,
                        OP_LESS_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_GREATER: {
    result = emit_binop(p_compiler,
                        OP_GREATER,
                        OP_GREATER_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_LESS_EQUAL: {
    result = emit_binop(p_compiler,
                        OP_LESS_EQUAL,
                        OP_LESS_EQUAL_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  case OPERATOR_BIN_GREATER_EQUAL: {
    result = emit_binop(p_compiler,
                        OP_GREATER_EQUAL,
                        OP_GREATER_EQUAL_LONG,
                        p_dest,
                        lhs.value,
                        rhs.value,
                        is_lhs_constant,
                        is_rhs_constant,
                        (ast_node*)p_binexpr);

    break;
  }
  default:
    CRASH_MSG(false, "unimplemented binary value operator.");
  }
  p_result->type = EXPRESSION_VALUE;
  p_result->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_result->lvalue = (lvalue){.kind = LVALUE_INVALID};

  p_result->count = 1;
  return result;
}

static bool compile_infix_binary_expression(compiler* p_compiler,
                                            ast_infix_binary_expression* p_expression,
                                            _register p_dest,
                                            uint32_t p_requested_count,
                                            expression_result* p_out) {
  ASSERT(p_requested_count <= 1);
  if (p_expression->_operator >= OPERATOR_RANGE_LOGICAL_BEGIN &&
      p_expression->_operator <= OPERATOR_RANGE_LOGICAL_END) {
    return compile_logical_operator(p_compiler, p_expression, p_dest, p_out);
  } else if (p_expression->_operator >= OPERATOR_RANGE_BIN_VALUE_BEGIN &&
             p_expression->_operator <= OPERATOR_RANGE_BIN_VALUE_END) {
    return compile_binary_value_operator(p_compiler, p_expression, p_dest, p_out);
  }
  ASSERT_MSG(false, "invalid binary operator.");
  return false;
}

static bool compile_assign_expression(compiler* p_compiler,
                                      ast_assign_expression* p_assign,
                                      _register p_dest,
                                      uint32_t p_requested_count,
                                      expression_result* p_out) {
  CRASH_MSG(p_requested_count <= 1, "unimplemented multi-assign.");
  lvalue lv = resolve_lvalue(p_compiler, p_assign->left);
  if (lv.kind == LVALUE_INVALID) {
    return false;
  }

  _register rhs_dest = p_dest;
  if (lv.kind == LVALUE_SUBSCRIPT) {
    if (!register_allocator_allocate_temp(&current_context(p_compiler)->register_allocator, &rhs_dest)) {
      report_oom(p_compiler, (ast_node*)p_assign);
      return false;
    }
  }
  expression_result right;
  if (!compile_expression(p_compiler, p_assign->right, rhs_dest, 1, &right)) {
    return false;
  }

  // hello previous qais!! why are you doing unconditional materialization here, despite the fact that writers will
  // materialize as they need? and why didn't the ai catch this in the throwaway ai experimental branches, but rather it
  // kept it until the very end! ~p_q~
  // update: indeed compiling with the materialization commented did not affect the current tests, so i am keeping this
  // comment until i make sure this wasn't a mistake!
  // update2: i think i had it figured out! since assign expression is strictly equal to the rhs (right associative),
  // thus the call to compile_expression for rhs, will naturally materialize into dest if it needed to produce a
  // location that is a register, and thus we don't need to force it here, since callers to compile_expression are
  // expected to know how to handle non-register locations. and the writers likewise know how to handle non-register
  // values.

  // if (!materialize_into_if_not_register(p_compiler, &right.value,
  // p_dest, (ast_node*)p_assign)) {
  //   return false;
  // }
  // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ bad >///<

  if (!store_lvalue(p_compiler, lv, right, (ast_node*)p_assign)) {
    return false;
  }
  *p_out = right;
  return true;
}

static bool compile_expressions_list(
    compiler* p_compiler, ast_expressions_list* p_list, uint32_t p_limit, _register* p_args_start, ast_node* p_author) {
  allocators* alloc = p_compiler->alloc;
  register_allocator* regalloc = &current_context(p_compiler)->register_allocator;
  if (p_list->count > p_limit) {
    string note = asprint(alloc, "limit is: %d.", p_limit);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("too many arguments.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, alloc);
    return false;
  }
  *p_args_start = (_register){0, REGISTER_FLAG_DEVNULL, REGISTER_OK};
  for (uint32_t i = 0; i < p_list->count; ++i) {
    _register argreg;
    if (!register_allocator_allocate_temp(regalloc, &argreg)) {
      return false;
    }
    ast_expression* arg = p_list->data[i];
    expression_result result;
    if (!compile_expression(p_compiler, arg, argreg, 1, &result)) {
      return false;
    }
    // arguments must be materialized into the window register, even register valued ones
    if (!materialize_into(p_compiler, &result.value, argreg, p_author)) {
      return false;
    }
    if (i == 0) {
      *p_args_start = argreg;
    }
  }
  return true;
}

bool compile_call_expression(compiler* p_compiler,
                             ast_call_expression* p_call,
                             _register p_dest,
                             uint32_t p_requested_count,
                             expression_result* p_out) {
  CRASH_MSG(p_requested_count <= 1, "unimplemented multi-result.");

  expression_result callable;
  if (!compile_expression(p_compiler, p_call->callable, p_dest, 1, &callable)) {
    return false;
  }
  // the callable must be moved into p_dest even when it already lives in another register
  if (!materialize_into(p_compiler, &callable.value, p_dest, (ast_node*)p_call)) {
    return false;
  }
  _register args;
  args.index = 0;
  args.flags = REGISTER_FLAG_NONE;
  args.errors = REGISTER_OK;
  if (!compile_expressions_list(p_compiler, &p_call->arguments, A_MAX, &args, (ast_node*)p_call)) {
    return false;
  }
  const uint32_t argc = p_call->arguments.count;
  const bool is_long = p_dest.index > a_MAX || (argc > 0 && args.index > a_MAX) || argc > b_MAX;
  if (is_long) {
    if (!emit_word2(p_compiler, encode_OPPABCQ(OP_CALL_LONG, false, p_dest.index, argc, 2, 0), (ast_node*)p_call)) {
      report_oom(p_compiler, (ast_node*)p_call);
      return false;
    }
  } else {
    if (!emit_word(p_compiler, encode_oppabc(OP_CALL, false, p_dest.index, argc, 2), (ast_node*)p_call)) {
      report_oom(p_compiler, (ast_node*)p_call);
      return false;
    }
  }
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->count = 1;
  p_out->type = EXPRESSION_VALUE;
  return true;
}

#define ARRAY_LITERAL_MAX C_MAX

static bool compile_array_expression(compiler* p_compiler,
                                     ast_array_expression* p_array,
                                     _register p_dest,
                                     uint32_t p_requested_count,
                                     expression_result* p_out) {
  ASSERT(p_requested_count <= 1);
  _register args_start;
  if (!compile_expressions_list(p_compiler, &p_array->elements, ARRAY_LITERAL_MAX, &args_start, (ast_node*)p_array)) {
    return false;
  }
  const bool is_long = p_dest.index > a_MAX || args_start.index > b_MAX || p_array->elements.count > c_MAX;
  if (is_long) {
    if (!emit_word2(p_compiler,
                    encode_OPPABCQ(OP_ARRAY_NEW_LONG, 0, p_dest.index, args_start.index, p_array->elements.count, 0),
                    (ast_node*)p_array)) {
      return false;
    }
  } else {
    if (!emit_word(p_compiler,
                   encode_oppabc(OP_ARRAY_NEW, 0, p_dest.index, args_start.index, p_array->elements.count),
                   (ast_node*)p_array)) {
      return false;
    }
  }
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->count = 1;
  p_out->type = EXPRESSION_VALUE;
  return true;
}

static bool compile_subscript_expression(compiler* p_compiler,
                                         ast_subscript_expression* p_subscript,
                                         _register p_dest,
                                         uint32_t p_requested_count,
                                         expression_result* p_out) {
  ASSERT_MSG(p_requested_count <= 1, "invalid requested count to compile_subscript_expression.");
  subscript sub = resolve_subscript(p_compiler, p_subscript);
  if (sub.base.errors != LOCATION_OK) {
    return false;
  }
  bool is_index_constant = false;
  // TODO: check if this is needed
  if (!materialize_into(p_compiler, &sub.base, p_dest, (ast_node*)p_subscript) ||
      !materialize_if_not_common(p_compiler, &is_index_constant, &sub.index, (ast_node*)p_subscript)) {
    return false;
  }

  const bool is_long = p_dest.index > a_MAX || sub.base.index > b_MAX || sub.index.index > c_MAX;
  if (is_long) {
    if (!emit_word2(
            p_compiler,
            encode_OPPABCQ(OP_INDEX_GET_LONG, is_index_constant, p_dest.index, sub.base.index, sub.index.index, 0),
            (ast_node*)p_subscript)) {
      return false;
    }
  } else {
    if (!emit_word(p_compiler,
                   encode_oppabc(OP_INDEX_GET, is_index_constant, p_dest.index, sub.base.index, sub.index.index),
                   (ast_node*)p_subscript)) {
      return false;
    }
  }

  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  p_out->lvalue = (lvalue){.kind = LVALUE_SUBSCRIPT, .loc.subscript = sub};
  p_out->count = 1;
  p_out->type = EXPRESSION_VALUE;
  return true;
}

static bool compile_postfix_unary_expression(compiler* p_compiler,
                                             ast_postfix_unary_expression* p_expression,
                                             _register p_dest,
                                             uint32_t p_requested_count,
                                             expression_result* p_out) {
  (void)p_compiler;
  (void)p_expression;
  (void)p_dest;
  (void)p_requested_count;
  (void)p_out;
  CRASH_MSG(false, "unimplemented postfix expression.");
  return false;
}

static bool compile_boolean_expression(compiler* p_compiler,
                                       ast_boolean_expression* p_boolean,
                                       _register p_dest,
                                       uint32_t p_requested_count,
                                       expression_result* p_out) {
  ASSERT(p_requested_count <= 1);
  if (p_requested_count == 0) {
    return true;
  }
  if (!emit_word(
          p_compiler,
          encode_oppA(ast_boolean_expression_get_value(p_boolean) ? OP_LOAD_TRUE : OP_LOAD_FALSE, false, p_dest.index),
          (ast_node*)p_boolean)) {
    report_oom(p_compiler, (ast_node*)p_boolean);
    return false;
  }
  p_out->count = 1;
  p_out->type = EXPRESSION_VALUE;
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  return true;
}

static bool compile_null_expression(compiler* p_compiler,
                                    ast_null_expression* p_null,
                                    _register p_dest,
                                    uint32_t p_requested_count,
                                    expression_result* p_out) {
  if (p_requested_count == 0) {
    return true;
  }
  if (!emit_word2(
          p_compiler, encode_OPPABCQ(OP_LOAD_NULL, false, p_dest.index, p_requested_count, 0, 0), (ast_node*)p_null)) {
    report_oom(p_compiler, (ast_node*)p_null);
    return false;
  }
  p_out->count = p_requested_count;
  p_out->type = EXPRESSION_VALUE;
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  return true;
}

bool compile_function_expression(compiler* p_compiler,
                                 ast_function_expression* p_fu,
                                 _register p_dest,
                                 uint32_t p_requested_count,
                                 expression_result* p_out) {
  ASSERT(p_requested_count <= 1);
  if (p_requested_count == 0) {
    return true;
  }

  return compile_function_impl(p_compiler,
                               ok_create_string_view("<lambda>", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                               FUNCTION_FUNCTION,
                               p_fu->parameters,
                               p_fu->body,
                               p_dest,
                               p_out,
                               (ast_node*)p_fu);
}

static bool compile_function_impl(compiler* p_compiler,
                                  ok_string_view p_name,
                                  function_type p_type,
                                  ast_bindings_list p_params,
                                  ast_statement* p_body,
                                  _register p_dest,
                                  expression_result* p_out,
                                  ast_node* p_author) {
  allocators* alloc = p_compiler->alloc;
  if (p_params.count > UINT8_MAX) {
    string note = asprint(alloc, "limit is: %d", UINT8_MAX);
    error_at_noted(p_compiler,
                   p_author,
                   ok_create_string_view("too many function parameters.", OK_STRING_VIEW_CALCULATE_LENGTH, true),
                   ok_create_string_view_from_string(note));
    string_deinit(&note, alloc);
    return false;
  }
  if (!begin_context(p_compiler, p_name, p_type, p_params.count, p_author)) {
    return false;
  }
  if (!begin_scope(p_compiler, p_author)) {
    end_context(p_compiler);
    return false;
  }
  variable_declaration decl = {.identifier = p_name, .flags = DECLARATION_NONE};
  _register funtion_name = add_local(p_compiler, decl, p_author);
  if (!IS_REGISTER_VALID(funtion_name)) {
    end_scope(p_compiler, p_author);
    end_context(p_compiler);
    return false;
  }
  location loc = {funtion_name.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  if (!define_variable(
          p_compiler,
          loc,
          (expression_result){EXPRESSION_LVALUE | EXPRESSION_VALUE, loc, (lvalue){LVALUE_VARIABLE, {loc}}, 1},
          p_author)) {
    end_scope(p_compiler, p_author);
    end_context(p_compiler);
    return false;
  }

  for (uint32_t i = 0; i < p_params.count; ++i) {
    ast_binding* binding = p_params.data[i];
    variable_declaration decl = {
        .identifier = ast_identifier_expression_get_value((ast_identifier_expression*)binding->lvalue),
        .flags = variable_declaration_flags_from_modifiers(DECLARATION_NONE, binding->modifiers)};
    _register param = declare_variable(p_compiler, decl, (ast_node*)binding);
    if (!IS_REGISTER_VALID(param)) {
      end_scope(p_compiler, p_author);
      end_context(p_compiler);
      return false;
    }
    location loc = {param.index, LOCATION_KIND_REGISTER, LOCATION_OK};

    if (!define_variable(
            p_compiler,
            loc,
            (expression_result){EXPRESSION_LVALUE | EXPRESSION_VALUE, loc, (lvalue){LVALUE_VARIABLE, {loc}}, 1},
            (ast_node*)binding)) {
      end_scope(p_compiler, p_author);
      end_context(p_compiler);
      return false;
    }
  }
  if (!compile_statement(p_compiler, p_body)) {
    end_scope(p_compiler, p_author);
    end_context(p_compiler);
    return false;
  }

  if (!emit_default_return(p_compiler, (ast_node*)p_body)) {
    end_scope(p_compiler, p_author);
    end_context(p_compiler);
    return false;
  }

  if (!end_scope(p_compiler, p_author)) {
    end_context(p_compiler);
    return false;
  }

  compile_context* function_ctx = current_context(p_compiler);
  object_function* proto = function_ctx->function.function;
  proto->registers = function_ctx->register_allocator.registers_count; // frame size for vm
  gc_guard_up(alloc->gc, OBJECT_AS_VALUE(proto));

  if (function_ctx->upvalues.count > 0 &&
      !upvalue_descriptor_array_grow(&proto->upvalues, function_ctx->upvalues.count)) {
    end_context(p_compiler);
    report_oom(p_compiler, p_author);
    gc_guard_down(alloc->gc);
    return false;
  }

  for (uint32_t i = 0; i < function_ctx->upvalues.count; ++i) {
    upvalue up = function_ctx->upvalues.data[i];
    upvalue_descriptor_array_append(&proto->upvalues,
                                    (upvalue_descriptor){up.index, (up.flags & UPVALUE_FLAG_LOCAL) != 0});
  }

#if defined(OK_DEBUG_DUMP_CODE) // this is really useful
  disassembler disassembler;
  disassembler_specs specs = {.chunk = &proto->chunk, .globals_store = p_compiler->globals_store};
  disassembler_init(&disassembler, specs);
  debug_disassemble_chunk(&disassembler, proto->name->string.chars);
  disassembler_deinit(&disassembler);
#endif // defined (OK_DEBUG_DUMP_CODE)

  compile_context_deinit(function_ctx, p_compiler->alloc);
  ASSERT(compile_contexts_pop(&p_compiler->contexts));
  constant kproto = add_constant(p_compiler, OBJECT_AS_VALUE(proto), p_author);
  gc_guard_down(alloc->gc);
  if (!IS_CONSTANT_VALID(kproto)) {
    return false;
  }

  bool is_long = p_dest.index > aprime_MAX || kproto.index > bprime_MAX;
  if (is_long) {
    if (!emit_word2(p_compiler, encode_OPPABCQ(OP_CLOSURE_LONG, false, p_dest.index, kproto.index, 0, 0), p_author)) {
      return false;
    }
  } else {
    if (!emit_word(p_compiler, encode_oppabprime(OP_CLOSURE, false, p_dest.index, kproto.index), p_author)) {
      return false;
    }
  }
  p_out->type = EXPRESSION_VALUE;
  p_out->lvalue = (lvalue){.kind = LVALUE_INVALID};
  p_out->count = 1;
  p_out->value = (location){p_dest.index, LOCATION_KIND_REGISTER, LOCATION_OK};
  return true;
}
