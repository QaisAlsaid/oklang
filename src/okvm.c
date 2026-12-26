#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "okvm.h"
#if defined(OK_PARANOID)
#define OK_TRACE_EXECUTION
#endif // defined(OK_PARANOID)
#if defined(OK_TRACE_EXECUTION)
#include "okdebug.h"
#endif // defined(OK_TRACE_EXECUTION)

#include "okarray.h"
#include "okgc.h"
#include "okglobals_store.h"
#include "okobject.h"
#include "okutils.h"

#define STACK_SIZE 256

static void runtime_error(vm* p_vm, const char* p_fmt, ...);
static bool call_value(vm* p_vm,
                       execution_state* p_exe,
                       register_file* p_reg,
                       uint32_t p_base,
                       uint16_t p_callee,
                       uint16_t p_argc,
                       uint32_t p_retc);
static object_upvalue* capture_upvalue(vm* p_vm, execution_state* p_exe, uint32_t p_register);
static void close_upvalues(execution_state* p_exe, uint32_t p_uptill);
static interpret_result run_until(vm* p_vm, uint32_t p_call_depth);
static interpret_result create_closure(
    vm* p_vm, execution_state* p_exe, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, uint16_t p_src);
void interpret_result_deinit(interpret_result* p_interpret_result) {
  (void)p_interpret_result;
}

static inline void vm_consume_pending_error(execution_state* p_exe) {
  if (p_exe->native_call_depth == 0) {
    p_exe->error_pending = false;
  }
}

static interpret_result vm_error(execution_state* p_exe) {
  vm_consume_pending_error(p_exe);
  interpret_result result = {.status = RUNTIME_ERROR, .top_level_return = NULL_AS_VALUE()};
  return result;
}

void vm_init(vm* p_vm, vm_specs p_specs) {
  p_vm->alloc = p_specs.alloc;
  p_vm->objects_store = p_specs.objects_store;
  p_vm->globals_store = p_specs.globals_store;
  p_vm->source = NULL;
  p_vm->ok = p_specs.ok;
  p_vm->current_execution_state = p_vm->alloc->allocate(p_vm->alloc, sizeof(execution_state));
  p_vm->current_execution_state->open_upvalues = NULL;
  p_vm->current_execution_state->native_has_error = false;
  p_vm->current_execution_state->error_pending = false;
  p_vm->current_execution_state->native_call_depth = 0;
  string_init(&p_vm->current_execution_state->native_error_message, NULL, 0, false, p_vm->alloc);
  register_file_init_warm(&p_vm->current_execution_state->registers, STACK_SIZE, p_specs.alloc);
  call_stack_init(&p_vm->current_execution_state->call_stack, p_specs.alloc, NULL);
}

void vm_deinit(vm* p_vm) {
  p_vm->source = NULL;
  p_vm->globals_store = NULL;
  p_vm->objects_store = NULL;
  p_vm->ok = NULL;
  call_stack_deinit(&p_vm->current_execution_state->call_stack);
  register_file_deinit(&p_vm->current_execution_state->registers);
  p_vm->current_execution_state->open_upvalues = NULL;
  p_vm->current_execution_state->native_call_depth = 0;
  p_vm->current_execution_state->native_has_error = false;
  p_vm->current_execution_state->error_pending = false;
  string_deinit(&p_vm->current_execution_state->native_error_message, p_vm->alloc);
  p_vm->alloc->release(p_vm->alloc, p_vm->current_execution_state);
}

bool vm_native_error(vm* p_vm, ok_string_view p_message) {
  execution_state* exe = p_vm->current_execution_state;
  if (exe->native_call_depth == 0) {
    return false;
  }
  exe->native_has_error = true;
  exe->native_error_message = create_string_from_string_view(p_message, p_vm->alloc);
  return true;
}

interpret_result vm_interpret(vm* p_vm, interpret_specs p_specs) {
  execution_state* exe = p_vm->current_execution_state;
  register_file* reg = &exe->registers;
  p_vm->source = p_specs.source; // TODO: having it this way means only one source per vm. but it's ok will fix soon.
  value vfn = OBJECT_AS_VALUE(p_specs.function);
  gc_guard_up(p_vm->alloc->gc, vfn); // TODO array based gc guard
  // reg->array.data[exe->registers.top] = vfn;
  object_specs s = {p_vm->alloc, p_vm->objects_store};
  object_closure* closure = create_object_closure(p_specs.function, &s);
  if (closure == NULL) {
    interpret_result res = {.status = RUNTIME_ERROR, .top_level_return = NULL_AS_VALUE()};
    return res;
  }
  reg->array.data[reg->top] = OBJECT_AS_VALUE(closure); // call register

  reg->top += 1;
  gc_guard_down(p_vm->alloc->gc);
  if (!call_value(p_vm, p_vm->current_execution_state, reg, 0, 0, 0, 0)) {
    return vm_error(p_vm->current_execution_state);
  }
  interpret_result interpret_result = run_until(p_vm, 0);
  if (interpret_result.status != RUNTIME_OK) {
    vm_consume_pending_error(p_vm->current_execution_state);
  }
  return interpret_result;
}

interpret_result vm_call(vm* p_vm, value p_callee, uint32_t p_argc) {
  (void)p_callee; // TODO?
  execution_state* exe = p_vm->current_execution_state;
  register_file* reg = &exe->registers;
  const uint32_t call_depth = exe->call_stack.count;
  const uint32_t base = reg->top - p_argc - 1;

  if (!call_value(p_vm, exe, reg, base, 0, p_argc, 1)) {
    return vm_error(exe);
  }
  if (exe->call_stack.count == call_depth) {
    interpret_result result = {.status = RUNTIME_OK,
                               .top_level_return = reg->array.data[base]}; // TODO multiple returns
    return result;
  }
  interpret_result result = run_until(p_vm, call_depth);
  if (result.status != RUNTIME_OK) {
    vm_consume_pending_error(exe);
  }
  return result;
}

static inline bool is_falsy(value p_value) {
  return (IS_VALUE_STRICTLY_BOOL(p_value) && !VALUE_AS_BOOL(p_value)) || IS_VALUE_STRICTLY_NULL(p_value);
}

static inline value resolve_operand(call_frame* p_frame, register_file* p_reg, uint16_t p_index, bool p_is_constant) {
  if (p_is_constant) {
    return p_frame->closure->function->chunk.constants.data[p_index];
  }
  return p_reg->array.data[p_frame->registers_base + p_index];
}

static interpret_result perform_not(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_on) {
  const uint32_t base = p_frame->registers_base;
  value on = p_on;
  if (IS_VALUE_NUMBER(on)) {
    goto invalid;
  }
  if (IS_VALUE_BOOL(on)) {
    on = BOOL_AS_VALUE(!VALUE_AS_BOOL(on));
  } else if (IS_VALUE_OBJECT(on)) {
    goto invalid;
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operand for unary '!'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  p_reg->array.data[base + p_dest] = on;
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_negate(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_on) {
  const uint32_t base = p_frame->registers_base;
  value on = p_on;
  if (IS_VALUE_NUMBER(on)) {
    on ^= SIGN_BIT; // ultra fast
  } else if (IS_VALUE_INT(on)) {
    on ^= INT_PAYLOAD_SIGN; // INT_AS_VALUE(-VALUE_AS_INT(on));
  } else if (IS_VALUE_OBJECT(on)) {
    goto invalid;
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operand for unary '-'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  p_reg->array.data[base + p_dest] = on;
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

// TODO: pls pls these 2 functions look horrible

static interpret_result
perform_index_get(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_on, value p_index) {
  const uint32_t base = p_frame->registers_base;
  if (IS_VALUE_ARRAY(p_on)) {
    object_array* arr = VALUE_AS_ARRAY(p_on);
    if (IS_VALUE_NUMBER(p_index)) {
      const double n = VALUE_AS_NUMBER(p_index);
      if (isfinite(n) && trunc(n) == n) {
        const int64_t ni = (uint64_t)n;
        if ((size_t)ni < arr->array.count && ni >= 0) {
          p_reg->array.data[base + p_dest] = arr->array.data[ni];
        } else {
          runtime_error(p_vm, "index out of range.");
          goto invalid;
        }
      } else {
        goto invalid_index;
      }
    } else {
    invalid_index:
      runtime_error(p_vm, "invalid index type, must be a whole number.");
      goto invalid;
    }
  } else {
    runtime_error(p_vm, "type is not subscriptable.");
  invalid: {
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_index_set(vm* p_vm, register_file* p_reg, call_frame* p_frame, value p_on, value p_index, value p_value) {
  (void)p_reg;
  (void)p_frame;
  if (IS_VALUE_ARRAY(p_on)) {
    object_array* arr = VALUE_AS_ARRAY(p_on);
    if (IS_VALUE_NUMBER(p_index)) {
      const double n = VALUE_AS_NUMBER(p_index);
      if (isfinite(n) && trunc(n) == n) {
        const int64_t ni = (uint64_t)n;
        if ((size_t)ni < arr->array.count && ni >= 0) {
          arr->array.data[ni] = p_value;
        } else {
          runtime_error(p_vm, "index out of range.");
          goto invalid;
        }
      } else {
        goto invalid_index;
      }
    } else {
    invalid_index:
      runtime_error(p_vm, "invalid index type, must be a whole number.");
      goto invalid;
    }
  } else {
    runtime_error(p_vm, "type does not support subscript assignment.");
  invalid: {
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_add(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) + VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) + VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = INT_AS_VALUE(VALUE_AS_INT(lhs) + VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_INT(lhs) + VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    goto invalid;
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '+'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  p_reg->array.data[base + p_dest] = lhs;
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_subtract(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) - VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) - VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = INT_AS_VALUE(VALUE_AS_INT(lhs) - VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_INT(lhs) - VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    goto invalid;
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '-'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  p_reg->array.data[base + p_dest] = lhs;
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_multiply(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) * VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) * VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = INT_AS_VALUE(VALUE_AS_INT(lhs) * VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = NUMBER_AS_VALUE(VALUE_AS_INT(lhs) * VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    goto invalid;
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '*'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  p_reg->array.data[base + p_dest] = lhs;
  interpret_result res;
  res.status = RUNTIME_OK;
  return res;
}

static interpret_result
perform_divide(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      if (VALUE_AS_NUMBER(rhs) == 0.0f) {
        goto division_by_zero;
      }
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) / VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      if (VALUE_AS_INT(rhs) == 0) {
        goto division_by_zero;
      }
      lhs = NUMBER_AS_VALUE(VALUE_AS_NUMBER(lhs) / VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      if (VALUE_AS_INT(rhs) == 0) {
        goto division_by_zero;
      }
      lhs = INT_AS_VALUE(VALUE_AS_INT(lhs) / VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      if (VALUE_AS_NUMBER(rhs) == 0.0f) {
        goto division_by_zero;
      }
      lhs = NUMBER_AS_VALUE(VALUE_AS_INT(lhs) / VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      goto invalid;
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    // TODO
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '/'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
division_by_zero: {
  runtime_error(p_vm, "division by zero.");
  interpret_result res;
  res.status = RUNTIME_ERROR;
  res.top_level_return = NULL_AS_VALUE();
  return res;
}
}

static interpret_result
perform_equal(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  (void)p_vm;
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) == VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) == VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) == VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) == VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                  VALUE_AS_STRING(p_rhs)->string.chars,
                                  string_get_length(&VALUE_AS_STRING(p_lhs)->string)) == 0);
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid:
    lhs = BOOL_AS_VALUE(lhs == rhs);
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static interpret_result
perform_not_equal(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  (void)p_vm;
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) != VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) != VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) != VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) != VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(!(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                    VALUE_AS_STRING(p_rhs)->string.chars,
                                    string_get_length(&VALUE_AS_STRING(p_lhs)->string)) == 0));
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid:
    lhs = BOOL_AS_VALUE(lhs != rhs);
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static interpret_result
perform_greater(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) > VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) > VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) > VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) > VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                  VALUE_AS_STRING(p_rhs)->string.chars,
                                  string_get_length(&VALUE_AS_STRING(p_lhs)->string)) > 0);
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '>'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static interpret_result
perform_less(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) < VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) < VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) < VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) < VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                  VALUE_AS_STRING(p_rhs)->string.chars,
                                  string_get_length(&VALUE_AS_STRING(p_lhs)->string)) < 0);
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '<'.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static interpret_result
perform_greater_equal(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) >= VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) >= VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) >= VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) >= VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                  VALUE_AS_STRING(p_rhs)->string.chars,
                                  string_get_length(&VALUE_AS_STRING(p_lhs)->string)) >= 0);
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '>='.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static interpret_result
perform_less_equal(vm* p_vm, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, value p_lhs, value p_rhs) {
  const uint32_t base = p_frame->registers_base;
  value lhs = p_lhs;
  value rhs = p_rhs;
  if (IS_VALUE_NUMBER(lhs)) {
    if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) <= VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_NUMBER(lhs) <= VALUE_AS_INT(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_INT(lhs)) {
    if (IS_VALUE_INT(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) <= VALUE_AS_INT(rhs));
    } else if (IS_VALUE_NUMBER(rhs)) {
      lhs = BOOL_AS_VALUE(VALUE_AS_INT(lhs) <= VALUE_AS_NUMBER(rhs));
    } else if (IS_VALUE_OBJECT(rhs)) {
      // TODO
      // not sure if we should allow this for objects or they have to be strictly lhs.
      // TBD after we add classes.
    } else {
      goto invalid;
    }
  } else if (IS_VALUE_OBJECT(lhs)) {
    if (IS_VALUE_STRING(lhs) && IS_VALUE_STRING(rhs)) {
      lhs = BOOL_AS_VALUE(strncmp(VALUE_AS_STRING(p_lhs)->string.chars,
                                  VALUE_AS_STRING(p_rhs)->string.chars,
                                  string_get_length(&VALUE_AS_STRING(p_lhs)->string)) <= 0);
    } else {
      goto invalid;
      // TODO others
    }
  } else {
  invalid: {
    runtime_error(p_vm, "invalid operands for binary '<='.");
    interpret_result res;
    res.status = RUNTIME_ERROR;
    res.top_level_return = NULL_AS_VALUE();
    return res;
  }
  }
  {
    p_reg->array.data[base + p_dest] = lhs;
    interpret_result res;
    res.status = RUNTIME_OK;
    return res;
  }
}

static inline void cleanup_frame(execution_state* p_exe, register_file* p_registers, call_frame* p_frame) {
  close_upvalues(p_exe, p_frame->registers_base);
  call_stack_pop(&p_exe->call_stack);
  if (p_exe->call_stack.count > 0) {
    call_frame* caller = &p_exe->call_stack.data[p_exe->call_stack.count - 1];
    p_registers->top = caller->registers_base + caller->closure->function->registers;
  } else {
    p_registers->top = 0;
  }
}

static inline uint16_t
return_n_from_frame(register_file* p_registers, call_frame* p_frame, uint16_t p_base, uint32_t p_count) {
  const uint32_t base = p_frame->registers_base + p_base;
  if (p_count == RETURN_COUNT_DYNAMIC) {
    p_count = p_registers->top - base;
  }
  uint16_t i = 0;
  uint32_t count = p_count;

  if (p_frame->return_count != RETURN_COUNT_DYNAMIC && count > p_frame->return_count) {
    count = p_frame->return_count;
  }
  for (; i < count; ++i) {
    p_registers->array.data[p_frame->return_base + i] = p_registers->array.data[base + i];
  }
  return i;
}

static inline uint16_t
return_1_from_frame(execution_state* p_exe, register_file* p_registers, call_frame* p_frame, uint16_t p_base) {
  const uint32_t base = p_frame->registers_base + p_base;
  if (p_frame->return_count < 1) {
    cleanup_frame(p_exe, p_registers, p_frame);
    return 0;
  }
  p_registers->array.data[p_frame->return_base] = p_registers->array.data[base];
  cleanup_frame(p_exe, p_registers, p_frame);
  return 1;
}

static uint16_t
return_from_frame(execution_state* p_exe, register_file* p_registers, call_frame* p_frame, uint16_t p_a, uint16_t p_b) {
  const uint32_t count = p_b == 0 ? RETURN_COUNT_DYNAMIC : p_b;
  const uint16_t result = return_n_from_frame(p_registers, p_frame, p_a, count);
  cleanup_frame(p_exe, p_registers, p_frame);
  return result;
}

static inline interpret_result top_level_return(register_file* p_registers, call_frame* p_frame, uint16_t p_returned) {
#if defined(OK_TRACE_EXECUTION)
  printf("[ ");
  for (value* reg = p_registers->array.data; reg < p_registers->array.data + p_registers->top; ++reg) {
    printf("[");
    value_debug_print(*reg);
    printf("]");
  }
  printf("]\n");
#endif // defined(OK_TRACE_EXECUTION)
  interpret_result result;
  // compiler doesn't allow more than 1 return from top level
  result.top_level_return = p_returned > 0 ? p_registers->array.data[p_frame->return_base] : NULL_AS_VALUE();
  result.status = RUNTIME_OK;
  return result;
}

interpret_result run_until(vm* p_vm, uint32_t p_call_depth) {
  execution_state* exe = p_vm->current_execution_state;
  call_frame* frame = &exe->call_stack.data[exe->call_stack.count - 1];
  register_file* reg = &exe->registers;
#define REG_AT(n) exe->registers.array.data[frame->registers_base + n]
  register word* ip = frame->ip;
#define READ_WORD() (*ip++)
#define JOIN_WORD(instruction) (((word2)READ_WORD() << 32u) | (word2)(instruction))

  for (;;) {
#if defined(OK_TRACE_EXECUTION)
    disassembler disassembler;
    disassembler_specs specs = {.chunk = &frame->closure->function->chunk, .globals_store = p_vm->globals_store};
    disassembler_init(&disassembler, specs);

    printf("[ ");
    for (value* r = exe->registers.array.data; r < exe->registers.array.data + exe->registers.top; ++r) {
      printf("[");
      value_debug_print(*r);
      printf("]");
    }
    printf("]\n");
    debug_disassemble_instruction(&disassembler, (uint32_t)(ip - frame->closure->function->chunk.code.data));
#endif // defined(OK_TRACE_EXECUTION)

    word instruction = READ_WORD();
    switch (op_of(instruction)) {
    case OP_NOP: {
      break;
    }
    case OP_MOVE: {
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      REG_AT(ap) = REG_AT(bp);
      break;
    }
    case OP_MOVE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      REG_AT(A) = REG_AT(B);
      break;
    }
    case OP_LOAD_CONSTANT: {
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      REG_AT(ap) = frame->closure->function->chunk.constants.data[bp];
      break;
    }
    case OP_LOAD_CONSTANT_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      REG_AT(A) = frame->closure->function->chunk.constants.data[B];
      break;
    }
    case OP_JUMP: {
      ip += Alarge_of(instruction);
      break;
    }
    case OP_LOOP: {
      ip -= Alarge_of(instruction);
      break;
    }
    case OP_JUMP_IF: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const bool p = p_of(words);
      const bool jump = p ^ is_falsy(REG_AT(B));
      ip += jump * A;
      break;
    }
    case OP_JUMP_IF_SET: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      const bool p = p_of(words);
      const bool jump = p ^ is_falsy(REG_AT(B));
      if (jump) {
        ip += A;
        REG_AT(C) = REG_AT(B);
      }
      break;
    }
    case OP_LOAD_NULL: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      for (uint32_t i = A; i < (uint32_t)A + (uint32_t)B; ++i) {
        REG_AT(i) = NULL_AS_VALUE();
      }
#ifdef OK_TRACE_GLOBALS
      fprintf(stderr,
              "[tg] NULL r[%u..r[%u) in %s\n",
              A,
              (uint32_t)A + B,
              frame->closure->function->name ? frame->closure->function->name->string.chars : "?");
#endif
      break;
    }
    case OP_LOAD_FALSE: {
      const uint16_t A = Alarge_of(instruction);
      REG_AT(A) = BOOL_AS_VALUE(false);
      break;
    }
    case OP_LOAD_TRUE: {
      const uint16_t A = Alarge_of(instruction);
      REG_AT(A) = BOOL_AS_VALUE(true);
      break;
    }
    case OP_LOAD_GLOBAL: {
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      REG_AT(ap) = p_vm->globals_store->global_values.data[bp];
#ifdef OK_TRACE_GLOBALS
      fprintf(stderr, "[tg] L  g[%u] -> r[%u]  bits=0x%016llx\n", bp, ap, (unsigned long long)REG_AT(ap));
#endif
      break;
    }
    case OP_LOAD_GLOBAL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      REG_AT(A) = p_vm->globals_store->global_values.data[B];
#ifdef OK_TRACE_GLOBALS
      fprintf(stderr, "[tg] L  g[%u] -> r[%u] (long)  bits=0x%016llx\n", B, A, (unsigned long long)REG_AT(A));
#endif
      break;
    }
    case OP_STORE_GLOBAL: {
      const bool p = p_of(instruction);
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      p_vm->globals_store->global_values.data[ap] = resolve_operand(frame, reg, bp, p);
#ifdef OK_TRACE_GLOBALS
      fprintf(stderr,
              "[tg] S  g[%u] <- %s[%u]  bits=0x%016llx\n",
              ap,
              p ? "k" : "r",
              bp,
              (unsigned long long)p_vm->globals_store->global_values.data[ap]);
#endif
      break;
    }
    case OP_STORE_GLOBAL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      p_vm->globals_store->global_values.data[A] = resolve_operand(frame, reg, B, p);
#ifdef OK_TRACE_GLOBALS
      fprintf(stderr,
              "[tg] S  g[%u] <- %s[%u] (long)  bits=0x%016llx\n",
              A,
              p ? "k" : "r",
              B,
              (unsigned long long)p_vm->globals_store->global_values.data[A]);
#endif
      break;
    }
    case OP_LOAD_UPVALUE: {
      uint16_t ap = aprime_of(instruction);
      uint16_t bp = bprime_of(instruction);
      REG_AT(ap) = *object_upvalue_get_value(frame->closure->upvalues.data[bp], reg->array.data);
      break;
    }
    case OP_LOAD_UPVALUE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      REG_AT(A) = *object_upvalue_get_value(frame->closure->upvalues.data[B], reg->array.data);
      break;
    }
    case OP_STORE_UPVALUE: {
      const bool p = p_of(instruction);
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      *object_upvalue_get_value(frame->closure->upvalues.data[ap], reg->array.data) =
          resolve_operand(frame, reg, bp, p);
      break;
    }
    case OP_STORE_UPVALUE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      *object_upvalue_get_value(frame->closure->upvalues.data[A], reg->array.data) = resolve_operand(frame, reg, B, p);
      break;
    }
    case OP_CLOSE_UPVALUES: {
      const uint16_t A = Alarge_of(instruction);
      close_upvalues(exe, frame->registers_base + A);
      break;
    }
    case OP_CALL: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      frame->ip = ip;
      if (!call_value(p_vm,
                      exe,
                      reg,
                      frame->registers_base,
                      a,
                      p ? reg->top - (frame->registers_base + a + 1) : b,
                      c == 0 ? RETURN_COUNT_DYNAMIC : (uint32_t)c - 1)) {
        interpret_result result;
        result.status = RUNTIME_ERROR;
        result.top_level_return = NULL_AS_VALUE();
        return result;
      }
      // not sure if exe is gonna be modified here or not (resume??) but we set it anyways
      exe = p_vm->current_execution_state;
      reg = &exe->registers;
      frame = &exe->call_stack.data[exe->call_stack.count - 1];
      ip = frame->ip;
      break;
    }
    case OP_CALL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      frame->ip = ip;
      if (!call_value(p_vm,
                      exe,
                      reg,
                      frame->registers_base,
                      A,
                      p ? reg->top - (frame->registers_base + A + 1) : B,
                      C == 0 ? RETURN_COUNT_DYNAMIC : (uint32_t)C - 1)) {
        interpret_result result;
        result.status = RUNTIME_ERROR;
        result.top_level_return = NULL_AS_VALUE();
        return result;
      }
      // not sure if exe is gonna be modified here or not (resume??) but we set it anyways
      exe = p_vm->current_execution_state;
      reg = &exe->registers;
      frame = &exe->call_stack.data[exe->call_stack.count - 1];
      ip = frame->ip;
      break;
    }
    case OP_RETURN: {
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      const uint16_t returned = return_from_frame(exe, reg, frame, ap, bp);
      if (exe->call_stack.count == p_call_depth) {
        return top_level_return(reg, frame, returned);
      }
      frame = &exe->call_stack.data[exe->call_stack.count - 1];
      ip = frame->ip;
      break;
    }
    case OP_RETURN_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t returned = return_from_frame(exe, reg, frame, A, B);
      if (exe->call_stack.count == p_call_depth) {
        return top_level_return(reg, frame, returned);
      }
      frame = &exe->call_stack.data[exe->call_stack.count - 1];
      ip = frame->ip;
      break;
    }
    case OP_RETURN_1: {
      const bool p = p_of(instruction);
      const uint16_t A = Alarge_of(instruction);
      if (p) {
        REG_AT(A) = NULL_AS_VALUE(); // implicit return: value is null
      }
      const uint16_t returned = return_1_from_frame(exe, reg, frame, A);
      if (exe->call_stack.count == p_call_depth) {
        return top_level_return(reg, frame, returned);
      }
      frame = &exe->call_stack.data[exe->call_stack.count - 1];
      ip = frame->ip;
      break;
    }
    case OP_CLOSURE: {
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      interpret_result result = create_closure(p_vm, exe, reg, frame, ap, bp);
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_CLOSURE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      interpret_result result = create_closure(p_vm, exe, reg, frame, A, B);
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_INDEX_SET: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result result =
          perform_index_set(p_vm, reg, frame, REG_AT(a), resolve_operand(frame, reg, b, p), REG_AT(c));
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_INDEX_SET_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(words);
      const uint8_t a = a_of(words);
      const uint8_t b = b_of(words);
      const uint8_t c = c_of(words);
      const bool q = q_of(words);
      interpret_result result = perform_index_set(
          p_vm, reg, frame, REG_AT(a), resolve_operand(frame, reg, b, p), resolve_operand(frame, reg, c, q));
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_INDEX_GET: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result result = perform_index_get(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_INDEX_GET_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result result = perform_index_get(p_vm, reg, frame, A, REG_AT(B), resolve_operand(frame, reg, C, p));
      if (result.status != RUNTIME_OK) {
        return result;
      }
      break;
    }
    case OP_ARRAY_NEW: {
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      object_specs s = {.alloc = p_vm->alloc, .store = p_vm->objects_store};
      object_array* arr = create_object_array(reg->array.data + frame->registers_base + b, c, &s);
      if (arr == NULL) {
        runtime_error(p_vm, "out of memory: can't allocate array.");
        interpret_result result = {RUNTIME_ERROR, NULL_AS_VALUE()};
        return result;
      }
      REG_AT(a) = OBJECT_AS_VALUE(arr);
      break;
    }
    case OP_ARRAY_NEW_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      object_specs s = {.alloc = p_vm->alloc, .store = p_vm->objects_store};
      object_array* arr = create_object_array(reg->array.data + frame->registers_base + B, C, &s);
      if (arr == NULL) {
        runtime_error(p_vm, "out of memory: can't allocate array.");
        interpret_result result = {RUNTIME_ERROR, NULL_AS_VALUE()};
        return result;
      }
      REG_AT(A) = OBJECT_AS_VALUE(arr);
      break;
    }
    case OP_NOT: {
      const bool p = p_of(instruction);
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      interpret_result res = perform_not(p_vm, reg, frame, ap, resolve_operand(frame, reg, bp, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_NOT_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      interpret_result res = perform_not(p_vm, reg, frame, A, resolve_operand(frame, reg, B, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_NEGATE: {
      const bool p = p_of(instruction);
      const uint16_t ap = aprime_of(instruction);
      const uint16_t bp = bprime_of(instruction);
      interpret_result res = perform_negate(p_vm, reg, frame, ap, resolve_operand(frame, reg, bp, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_NEGATE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      interpret_result res = perform_negate(p_vm, reg, frame, A, resolve_operand(frame, reg, B, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_ADD: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_add(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_ADD_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_add(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_SUBTRACT: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_subtract(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_SUBTRACT_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_subtract(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_MULTIPLY: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_multiply(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_MULTIPLY_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_multiply(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_DIVIDE: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_divide(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_DIVIDE_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_divide(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_EQUALS: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_equal(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_EQUALS_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_equal(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_NOT_EQUAL: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_not_equal(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_NOT_EQUAL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_not_equal(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_GREATER: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_greater(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_GREATER_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_greater(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_LESS: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_less(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_LESS_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_less(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_GREATER_EQUAL: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_greater_equal(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_GREATER_EQUAL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res = perform_greater_equal(
          p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_LESS_EQUAL: {
      const bool p = p_of(instruction);
      const uint8_t a = a_of(instruction);
      const uint8_t b = b_of(instruction);
      const uint8_t c = c_of(instruction);
      interpret_result res = perform_less_equal(p_vm, reg, frame, a, REG_AT(b), resolve_operand(frame, reg, c, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_LESS_EQUAL_LONG: {
      const word2 words = JOIN_WORD(instruction);
      const bool p = p_of(instruction);
      const bool q = q_of(words);
      const uint16_t A = A_of(words);
      const uint16_t B = B_of(words);
      const uint16_t C = C_of(words);
      interpret_result res =
          perform_less_equal(p_vm, reg, frame, A, resolve_operand(frame, reg, B, q), resolve_operand(frame, reg, C, p));
      if (res.status != RUNTIME_OK) {
        return res;
      }
      break;
    }
    case OP_PRINT: {
      const bool p = p_of(instruction);
      value_debug_print(resolve_operand(frame, reg, Alarge_of(instruction), p));
      putchar('\n');
      break;
    }
    }
  }
#undef READ_BYTE
#undef READ_CONSTANT
#undef BIN_OP
}

void runtime_error(vm* p_vm, const char* p_fmt, ...) {
  execution_state* exe = p_vm->current_execution_state;
  va_list ap;

  if (exe->call_stack.count > 0) {
    call_frame* frame = &exe->call_stack.data[exe->call_stack.count - 1];

    size_t instruction = frame->ip - frame->closure->function->chunk.code.data - 1;

    ok_line_info_repeated* info = chunk_find_line_info(&frame->closure->function->chunk, instruction);

    if (info != NULL && p_vm->source != NULL) {
      fprintf(stderr, "\n%s:%d:%d ", p_vm->source->path, info->line_info.line, info->line_info.offset);
    }
  }

  va_start(ap, p_fmt);
  vfprintf(stderr, p_fmt, ap);
  va_end(ap);
  fputc('\n', stderr);

  if (exe->call_stack.count > 0) {
    fputs("stack trace (most recent call last):\n", stderr);

    for (uint32_t i = 0; i < exe->call_stack.count; ++i) {
      call_frame* frame = &exe->call_stack.data[i];

      uint32_t instruction = frame->ip - frame->closure->function->chunk.code.data - 1;

      ok_line_info_repeated* info = chunk_find_line_info(&frame->closure->function->chunk, instruction);

      if (info != NULL && p_vm->source != NULL) {
        fprintf(stderr,
                "%s:%d:%d in %s.\n",
                p_vm->source->path,
                info->line_info.line,
                info->line_info.offset,
                frame->closure->function->name->string.chars);
      } else {
        fprintf(stderr,
                "%s in %s.\n",
                p_vm->source != NULL ? p_vm->source->path : "<host>",
                frame->closure->function->name->string.chars);
      }
    }
  }

  exe->registers.top = 0;
  exe->call_stack.count = 0;
  exe->error_pending = true;
}

static inline bool call(vm* p_vm,
                        execution_state* p_exe,
                        register_file* p_reg,
                        object_closure* p_closure,
                        uint32_t p_callee,
                        uint16_t p_argc,
                        uint32_t p_retc) {
  if (p_argc != p_closure->function->arity) {
    runtime_error(p_vm,
                  "invalid call to '%s': expected %d arguments, got: %d.",
                  p_closure->function->name->string.chars,
                  p_closure->function->arity,
                  p_argc);
    return false;
  }
  const uint32_t frame_top = p_callee + p_closure->function->registers;
  if (frame_top > p_reg->array.capacity) {
    // grow with headroom so we do not realloc on every nested call
    const uint32_t target = frame_top + (frame_top >> 1);
    const uint32_t new_capacity = target > (uint32_t)UINT16_MAX + 1 ? (uint32_t)UINT16_MAX + 1u : target;
    const uint32_t initialized_uptill = p_reg->array.capacity;
    if (!register_array_grow(&p_reg->array, new_capacity)) {
      runtime_error(p_vm, "out of memory: failed to grow register file.");
      return false;
    }
    for (uint32_t i = initialized_uptill; i < new_capacity; ++i) {
      p_reg->array.data[i] = NULL_AS_VALUE();
    }
  }
  {
    uint32_t first_unwritten = p_callee + p_argc + 1;
    if (first_unwritten > frame_top) {
      first_unwritten = frame_top;
    }
    for (uint32_t i = first_unwritten; i < frame_top; ++i) {
      p_reg->array.data[i] = NULL_AS_VALUE();
    }
  }
  p_reg->top = frame_top;
  call_frame frame;
  frame.closure = p_closure;
  frame.ip = p_closure->function->chunk.code.data;
  frame.registers_base = p_callee;
  frame.return_base = p_callee;
  frame.return_count = p_retc;
  return call_stack_append(&p_exe->call_stack, frame);
}

static inline bool call_native(vm* p_vm,
                               execution_state* p_exe,
                               register_file* p_reg,
                               object_native_function* p_native,
                               uint32_t p_callee,
                               uint16_t p_argc,
                               uint32_t p_retc) {
  (void)p_retc; // TODO?
  if (p_argc != p_native->arity) {
    runtime_error(p_vm,
                  "invalid call to native '%s': expected %d arguments, got: %d.",
                  p_native->name.chars,
                  p_native->arity,
                  p_argc);
    return false;
  }
  p_exe->native_call_depth++;
  value args_stash[UINT8_MAX];
  if (p_argc > 0) {
    memcpy(args_stash, p_reg->array.data + p_callee + 1, p_argc * sizeof(value));
  }
  // TODO: allow multiple
  value result = p_native->function(p_vm->ok, p_argc, args_stash);
  p_exe->native_call_depth--;
  if (p_exe->native_has_error) {
    runtime_error(p_vm, "%s", p_exe->native_error_message.chars);
    p_exe->native_has_error = false;
    string_deinit(&p_exe->native_error_message, p_vm->alloc);
    return false;
  }
  if (p_exe->error_pending) {
    return false;
  }
  gc_guard_up(p_vm->alloc->gc, result);
  p_exe->native_has_error = false;
  string_deinit(&p_exe->native_error_message, p_vm->alloc);
  register_file* reg = &p_exe->registers;
  if (p_exe->call_stack.count > 0) {
    call_frame* caller = &p_exe->call_stack.data[p_exe->call_stack.count - 1];
    reg->top = caller->registers_base + caller->closure->function->registers;
  } else {
    reg->top = p_callee;
  }
  reg->array.data[p_callee] = result;
  gc_guard_down(p_vm->alloc->gc);
  return true;
}

static bool call_value(vm* p_vm,
                       execution_state* p_exe,
                       register_file* p_reg,
                       uint32_t p_base,
                       uint16_t p_callee,
                       uint16_t p_argc,
                       uint32_t p_retc) {
  value callee = p_reg->array.data[p_base + p_callee];
  if (!IS_VALUE_STRICTLY_OBJECT(callee)) {
    goto invalid_call;
  }
  {
    object* obj = VALUE_AS_OBJECT(callee);
    switch (object_get_type(obj)) {
    case OBJ_CLOSURE:
      return call(p_vm, p_exe, p_reg, (object_closure*)obj, p_base + p_callee, p_argc, p_retc);
    case OBJ_NATIVE_FUNCTION:
      return call_native(p_vm, p_exe, p_reg, (object_native_function*)obj, p_base + p_callee, p_argc, p_retc);
    default:;
    }
  }
invalid_call:
  runtime_error(p_vm, "invalid call: value is not callable");
  return false;
}

static interpret_result create_closure(
    vm* p_vm, execution_state* p_exe, register_file* p_reg, call_frame* p_frame, uint16_t p_dest, uint16_t p_src) {
  (void)p_exe; // TODO?
  object_function* function = VALUE_AS_FUNCTION(p_frame->closure->function->chunk.constants.data[p_src]);
  object_specs s = {p_vm->alloc, p_vm->objects_store};
  object_closure* closure = create_object_closure(function, &s);
  if (closure == NULL) {
    runtime_error(p_vm, "out of memory: failed to allocate closure object.");
    interpret_result result = {.status = RUNTIME_ERROR, .top_level_return = NULL_AS_VALUE()};
    return result;
  }
  p_reg->array.data[p_frame->registers_base + p_dest] = OBJECT_AS_VALUE(closure);
  if (function->upvalues.count > 0 && !upvalue_array_grow(&closure->upvalues, function->upvalues.count)) {
    runtime_error(p_vm, "out of memory: failed to allocate closure upvalues.");
    interpret_result result = {.status = RUNTIME_ERROR, .top_level_return = NULL_AS_VALUE()};
    return result;
  }
  for (uint32_t i = 0; i < function->upvalues.count; ++i) {
    const upvalue_descriptor desc = function->upvalues.data[i];
    bool status = true;
    if (desc.is_local) {
      object_upvalue* upvalue =
          capture_upvalue(p_vm, p_vm->current_execution_state, p_frame->registers_base + desc.index);
      if (upvalue == NULL) {
        interpret_result result = {
            .status = RUNTIME_ERROR,
            .top_level_return = NULL_AS_VALUE(),
        };
        return result;
      }
      status = upvalue_array_append(&closure->upvalues, upvalue);
    } else {
      status = upvalue_array_append(&closure->upvalues, p_frame->closure->upvalues.data[desc.index]);
    }
    if (!status) {
      runtime_error(p_vm, "out of memory: failed to allocate closure upvalue.");
      return (interpret_result){.status = RUNTIME_ERROR, .top_level_return = NULL_AS_VALUE()};
    }
  }
  return (interpret_result){.status = RUNTIME_OK};
}
static object_upvalue* capture_upvalue(vm* p_vm, execution_state* p_exe, uint32_t p_register) {
  object_upvalue* prev = NULL;
  object_upvalue* upvalue = p_exe->open_upvalues;
  while (upvalue != NULL && object_upvalue_get_location(upvalue) > p_register) {
    prev = upvalue;
    upvalue = upvalue->next;
  }
  if (upvalue != NULL && object_upvalue_get_location(upvalue) == p_register) {
    return upvalue;
  }
  object_specs s = {p_vm->alloc, p_vm->objects_store};
  object_upvalue* captured = create_object_upvalue(p_register, &s);
  if (captured == NULL) {
    runtime_error(p_vm, "out of memory: failed to allocate memory for upvalue.");
    return NULL;
  }
  captured->next = upvalue;
  if (prev == NULL) {
    p_exe->open_upvalues = captured;
  } else {
    prev->next = captured;
  }
  return captured;
}

static void close_upvalues(execution_state* p_exe, uint32_t p_uptill) {
  while (p_exe->open_upvalues != NULL && object_upvalue_get_location(p_exe->open_upvalues) >= p_uptill) {
    object_upvalue* upvalue = p_exe->open_upvalues;
    upvalue->closed = p_exe->registers.array.data[object_upvalue_get_location(upvalue)];
    object_upvalue_set_closed(upvalue);
    p_exe->open_upvalues = upvalue->next;
  }
}

ARRAY_DEFINE(register_array, value, ARRAY_DEFAULT_TYPE_DEINIT)
ARRAY_DEFINE(call_stack, call_frame, ARRAY_DEFAULT_TYPE_DEINIT)

void register_file_init(register_file* p_registers, allocators* p_alloc) {
  p_registers->top = 0;
  register_array_init(&p_registers->array, p_alloc, NULL);
}

bool register_file_init_warm(register_file* p_registers, uint32_t p_initial_capacity, allocators* p_alloc) {
  register_file_init(p_registers, p_alloc);
  if (p_initial_capacity > 0) { // so we dont trigger free in the reallocate function.
    if (!register_array_grow(&p_registers->array, p_initial_capacity)) {
      return false;
    }
    for (uint32_t i = 0; i < p_initial_capacity; ++i) {
      p_registers->array.data[i] = NULL_AS_VALUE();
    }
  }
  return false;
}

void register_file_deinit(register_file* p_registers) {
  allocators* alloc = p_registers->array.alloc;
  register_array_deinit(&p_registers->array);
  register_file_init(p_registers, alloc);
}
