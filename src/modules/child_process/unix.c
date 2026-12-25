#ifndef _WIN32

#include <compat.h> // IWYU pragma: keep

#include <uv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddefer.h>
#include <string.h>

#include "ant.h"
#include "errors.h"
#include "internal.h"

#include "../process_stage.h"
#include "modules/process.h"
#include "child_process_internal.h"

static constexpr size_t SYNC_READ_SPILL = 4096;
static constexpr size_t SYNC_READ_MAX = 1u << 30;

typedef struct sync_run_s sync_run_t;

typedef struct {
  uv_pipe_t pipe;
  sync_run_t *run;
  ArrayBufferData *block;
  size_t len;
  size_t cap;
  bool open;
  char spill[SYNC_READ_SPILL];
} sync_reader_t;

struct sync_run_s {
  uv_loop_t loop;
  ant_process_stage_t process;
  uv_pipe_t stdin_pipe;
  uv_timer_t timer;
  uv_write_t write_req;
  sync_reader_t readers[2];
  size_t max_buffer;
  int64_t exit_status;
  int term_signal;
  int kill_signal;
  bool stdin_open;
  bool timer_open;
  bool timed_out;
  bool over_buffer;
  bool read_failed;
  bool exited;
};

static void sync_reader_close(sync_reader_t *reader) {
  if (!reader->open) return;
  reader->open = false;
  uv_close((uv_handle_t *)&reader->pipe, NULL);
}

static void sync_run_close_stdin(sync_run_t *run) {
  if (!run->stdin_open) return;
  run->stdin_open = false;
  uv_close((uv_handle_t *)&run->stdin_pipe, NULL);
}

static void sync_run_close_timer(sync_run_t *run) {
  if (!run->timer_open) return;
  run->timer_open = false;
  uv_close((uv_handle_t *)&run->timer, NULL);
}

static void sync_run_close_pipes(sync_run_t *run) {
  sync_run_close_stdin(run);
  sync_reader_close(&run->readers[0]);
  sync_reader_close(&run->readers[1]);
}

static void sync_run_kill(sync_run_t *run) {
  if (!run->exited) ant_process_stage_kill(&run->process, run->kill_signal);
  sync_run_close_pipes(run);
}

static void sync_reader_alloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
  sync_reader_t *reader = handle->data;
  size_t room = reader->cap - reader->len;

  if (room == 0) *buf = uv_buf_init(reader->spill, SYNC_READ_SPILL);
  else *buf = uv_buf_init((char *)(reader->block + 1) + reader->len, (unsigned int)(room < SYNC_READ_MAX ? room : SYNC_READ_MAX));
}

static bool sync_reader_append_spill(sync_reader_t *reader, size_t len) {
  size_t new_cap = reader->cap ? reader->cap * 2 : SYNC_READ_SPILL;
  ArrayBufferData *new_block = realloc(reader->block, sizeof(ArrayBufferData) + new_cap);
  if (!new_block) return false;

  reader->block = new_block;
  reader->cap = new_cap;
  memcpy((char *)(reader->block + 1) + reader->len, reader->spill, len);

  return true;
}

static void sync_reader_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  sync_reader_t *reader = stream->data;
  sync_run_t *run = reader->run;

  if (nread < 0) {
    sync_reader_close(reader);
    return;
  }

  size_t room = reader->len < run->max_buffer ? run->max_buffer - reader->len : 0;
  size_t take = (size_t)nread < room ? (size_t)nread : room;

  if (take > 0 && buf->base == reader->spill && !sync_reader_append_spill(reader, take)) {
    run->read_failed = true;
    sync_run_close_pipes(run);
    return;
  }

  reader->len += take;
  if (take < (size_t)nread) {
    run->over_buffer = true;
    sync_run_kill(run);
  }
}

static void sync_run_wrote(uv_write_t *req, int status) {
  sync_run_close_stdin(req->data);
}

static void sync_run_timeout(uv_timer_t *timer) {
  sync_run_t *run = timer->data;
  run->timed_out = true;
  sync_run_kill(run);
}

static void sync_run_exited(ant_process_stage_t *stage, int64_t exit_status, int term_signal) {
  sync_run_t *run = stage->owner;
  run->exit_status = exit_status;
  run->term_signal = term_signal;
  run->exited = true;
  sync_run_close_timer(run);
}

static void free_sync_exec_args(char **exec_args, bool use_shell) {
  if (!exec_args) return;
  if (use_shell) {
    free(exec_args[0]);
    free(exec_args[1]);
    free(exec_args[2]);
  }
  free(exec_args);
}


typedef struct {
  char *command;
  char **args;
  int arg_count;
  char **env;
  char **argv;
  bool argv_owned;
} sync_res_t;

static void sync_res_free(sync_res_t *res) {
  free_sync_exec_args(res->argv, res->argv_owned);
  free(res->command);
  child_free_env(res->env);
  child_free_args(res->args, res->arg_count);
  *res = (sync_res_t){0};
}

typedef struct {
  const char *input;
  size_t input_len;
  char encoding[SYNC_ENCODING_CAP];
  child_options_t child;
  stdio_spec_t stdio;
  bool stdio_specified;
  char label[128];
} sync_opts_t;

static ant_value_t sync_parse_options(
  ant_t *js, ant_value_t options, bool force_shell, sync_opts_t *opts, sync_res_t *res
) {
  *opts = (sync_opts_t){0};
  child_stdio_spec_init(&opts->stdio);

  ant_value_t parsed = child_parse_options(js, options, &opts->child);
  if (is_err(parsed)) return parsed;
  if (force_shell) opts->child.use_shell = true;
  if (opts->child.max_buffer == 0) opts->child.max_buffer = SIZE_MAX;
  if (!is_special_object(options)) return Ant_Value_Undefined;

  child_sync_value_bytes(js, js_get(js, options, "input"), &opts->input, &opts->input_len);
  ant_value_t stdio_val = js_get(js, options, "stdio");
  opts->stdio_specified = !is_undefined(stdio_val);
  
  ant_value_t stdio_result = child_parse_stdio_option(js, stdio_val, &opts->stdio, false);
  if (is_err(stdio_result)) return stdio_result;
  res->env = child_parse_env(js, js_get(js, options, "env"));

  child_sync_output_encoding(js, options, opts->encoding);

  return Ant_Value_Undefined;
}

static bool sync_build_argv(sync_res_t *res, const child_options_t *opts, size_t command_len) {
  bool use_shell = opts->use_shell;
  int count = use_shell ? 3 : res->arg_count + 1;
  res->argv = calloc((size_t)count + 1, sizeof(char *));
  if (!res->argv) return false;

  if (!use_shell) {
    res->argv[0] = opts->argv0 ? opts->argv0 : res->command;
    for (int i = 0; i < res->arg_count; i++) res->argv[i + 1] = res->args[i];
    return true;
  }

  size_t len = command_len + 1;
  for (int i = 0; i < res->arg_count; i++) len += strlen(res->args[i]) + 2;

  char *line = malloc(len);
  if (!line) return false;

  res->argv_owned = true;
  strcpy(line, res->command);
  for (int i = 0; i < res->arg_count; i++) {
    strcat(line, " ");
    strcat(line, res->args[i]);
  }

  res->argv[0] = strdup(opts->argv0 ? opts->argv0 : opts->shell ? opts->shell : "/bin/sh");
  res->argv[1] = strdup("-c");
  res->argv[2] = line;

  return res->argv[0] && res->argv[1];
}

static ant_value_t sync_build_spawn_error(
  ant_t *js, int uv_code, const char *file, const sync_opts_t *opts, const sync_res_t *res, sync_outcome_t *outcome
) {
  char syscall[224];
  snprintf(syscall, sizeof(syscall), "spawnSync %s", opts->label);

  ant_value_t error = child_syscall_error(js, uv_code, syscall, file);
  if (is_object_type(error)) {
    ant_value_t spawnargs = Ant_Array_Create(js);
    for (int i = 1; res->argv[i]; i++) js_arr_push(js, spawnargs, js_mkstr(js, res->argv[i], strlen(res->argv[i])));
    js_set(js, error, "spawnargs", spawnargs);
  }

  return child_sync_error_result(js, error, outcome);
}

static ant_value_t sync_build_result(
  ant_t *js, sync_run_t *run, const sync_opts_t *opts, sync_outcome_t *outcome
) {
  sync_reader_t *out = &run->readers[0];
  sync_reader_t *err = &run->readers[1];

  ant_value_t stdout_val = opts->stdio.standard[CHILD_STREAM_STDOUT].mode == STDIO_PIPE
    ? child_sync_take_output(js, &out->block, out->len, opts->encoding)
    : Ant_Value_Null;
  if (is_err(stdout_val)) return stdout_val;

  ant_value_t stderr_val = opts->stdio.standard[CHILD_STREAM_STDERR].mode == STDIO_PIPE
    ? child_sync_take_output(js, &err->block, err->len, opts->encoding)
    : Ant_Value_Null;
  if (is_err(stderr_val)) return stderr_val;

  outcome->pid = Ant_Value_FromNumber((double)ant_process_stage_pid(&run->process));

  if (run->term_signal) {
    const char *name = process_signal_name(run->term_signal);
    outcome->signal = name ? js_mkstr(js, name, strlen(name)) : Ant_Value_Null;
  } else outcome->status = Ant_Value_FromNumber((double)run->exit_status);

  int failure = run->timed_out ? UV_ETIMEDOUT : run->over_buffer ? UV_ENOBUFS : 0;
  if (failure) {
    char syscall[224];
    snprintf(syscall, sizeof(syscall), "spawnSync %s", opts->label);
    outcome->error = child_syscall_error(js, failure, syscall, NULL);
  }

  return child_sync_finish_outputs(js, outcome, stdout_val, stderr_val, opts->stdio.count);
}
ant_value_t child_spawn_sync(ant_native_params_t, bool force_shell, sync_outcome_t *outcome) {
  child_sync_outcome_init(outcome);
  if (nargs < 1) return js_mkerr(js, "spawnSync() requires a command");
  if (vtype(args[0]) != kTypeString) return js_mkerr(js, "Command must be a string");

  size_t command_len = 0;
  char *command = js_getstr(js, args[0], &command_len);
  if (!command) return js_mkerr(js, "Command must be a string");
  if (memchr(command, '\0', command_len))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Child process command cannot contain NUL bytes");

  sync_res_t res = {0};
  res.command = strndup(command, command_len);
  if (!res.command) return Ant_Error_CreateOutOfMemory(js);

  if (nargs >= 2 && js_is_array(args[1]))
    res.args = child_parse_args(js, args[1], &res.arg_count);
  if (res.arg_count < 0) {
    free(res.command);
    return Ant_Exception_Current(js);
  }

  sync_opts_t opts;
  ant_value_t parsed = sync_parse_options(js, child_process_options_arg(args, nargs), force_shell, &opts, &res);
  defer child_stdio_spec_free(&opts.stdio);
  defer child_options_free(&opts.child);

  if (is_err(parsed)) {
    sync_res_free(&res);
    return parsed;
  }

  outcome->stdio_specified = opts.stdio_specified;
  const char *file = !opts.child.use_shell ? res.command : opts.child.shell ? opts.child.shell : "/bin/sh";
  snprintf(opts.label, sizeof(opts.label), "%.120s", file);

  uv_stdio_container_t *stdio = calloc((size_t)opts.stdio.count, sizeof(*stdio));
  defer free(stdio);

  if (!stdio || !sync_build_argv(&res, &opts.child, command_len)) {
    sync_res_free(&res);
    return Ant_Error_CreateOutOfMemory(js);
  }

  sync_run_t run = {
    .max_buffer = opts.child.max_buffer,
    .kill_signal = opts.child.kill_signal,
  };

  if (uv_loop_init(&run.loop) != 0) {
    sync_res_free(&res);
    return js_mkerr(js, "Failed to create pipes");
  }

  for (int i = 0; i < opts.stdio.count; i++) {
    int source_fd = child_stdio_source_fd(&opts.stdio, i);
    bool piped = i < CHILD_STDIO_STANDARD && opts.stdio.standard[i].mode == STDIO_PIPE;

    if (piped && i == CHILD_STREAM_STDIN) {
      uv_pipe_init(&run.loop, &run.stdin_pipe, 0);
      run.stdin_open = true;
      ant_process_stdio_create_pipe(&stdio[i], (uv_stream_t *)&run.stdin_pipe, true);
    } else if (piped) {
      sync_reader_t *reader = &run.readers[i - CHILD_STREAM_STDOUT];
      uv_pipe_init(&run.loop, &reader->pipe, 0);
      reader->pipe.data = reader;
      reader->run = &run;
      reader->open = true;
      ant_process_stdio_create_pipe(&stdio[i], (uv_stream_t *)&reader->pipe, false);
    } else if (source_fd >= 0) ant_process_stdio_inherit_fd(&stdio[i], source_fd);
    else ant_process_stdio_ignore(&stdio[i]);
  }

  ant_process_stage_init(&run.process, &run, sync_run_exited, NULL);
  ant_process_spawn_spec_t spec = {
    .loop = &run.loop,
    .file = file,
    .args = res.argv,
    .env = res.env,
    .cwd = opts.child.cwd,
    .flags = opts.child.flags,
    .uid = opts.child.uid,
    .gid = opts.child.gid,
    .stdio = stdio,
    .stdio_count = opts.stdio.count,
  };

  int spawned = ant_process_stage_spawn(&run.process, &spec);
  if (spawned < 0) sync_run_close_pipes(&run);
  else {
    if (run.stdin_open && opts.input && opts.input_len > 0) {
      uv_buf_t input = { .base = (char *)opts.input, .len = opts.input_len };
      run.write_req.data = &run;
      if (uv_write(&run.write_req, (uv_stream_t *)&run.stdin_pipe, &input, 1, sync_run_wrote) != 0)
        sync_run_close_stdin(&run);
    } else sync_run_close_stdin(&run);

    for (int i = 0; i < 2; i++) {
      sync_reader_t *reader = &run.readers[i];
      if (reader->open && uv_read_start((uv_stream_t *)&reader->pipe, sync_reader_alloc, sync_reader_read) != 0)
        sync_reader_close(reader);
    }

    if (opts.child.timeout_ms > 0) {
      uv_timer_init(&run.loop, &run.timer);
      run.timer.data = &run;
      run.timer_open = true;
      uv_timer_start(&run.timer, sync_run_timeout, opts.child.timeout_ms, 0);
    }
  }

  uv_run(&run.loop, UV_RUN_DEFAULT);
  uv_loop_close(&run.loop);

  ant_value_t result;
  if (spawned < 0) result = sync_build_spawn_error(js, spawned, file, &opts, &res, outcome);
  else if (run.read_failed) result = js_mkerr(js, "Failed to read process output");
  else result = sync_build_result(js, &run, &opts, outcome);

  sync_res_free(&res);
  free(run.readers[0].block);
  free(run.readers[1].block);

  return result;
}

#endif
