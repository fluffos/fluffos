/*
 * This file specifies types and arguments for efuns.
 * An argument can have two different types with the syntax 'type1 | type2'.
 * An argument is marked as optional if it also takes the type 'void'.
 *
 */

#define OR_BUFFER | buffer

/* These next few efuns are used internally; do not remove them.
 * The leading _ is used to keep track of which efuns should exist,
 * but not be added to the identifier lookup table.
 * These names MUST exist, and may either be real efuns, or aliases
 * for another efun.  For example, one could remove clone_object
 * above, and change the internal one to:
 *
 * object _new(string, ...);
 */
/* used by X->f() */
unknown _call_other(object | string | object *, string | mixed *, ...);
/* used by (*f)(...) */
mixed _evaluate(mixed, ...);
/* default argument for some efuns */
object _this_object();
/* used for implicit float/int conversions */
int _to_int(string | float | int OR_BUFFER);
float _to_float(string | float | int);
/* used for implicit string/array -> buffer conversions */
buffer _to_buffer(string | buffer | mixed *);
/* used by new() */
object _new(string, ...);

unknown call_other _call_other(object | string | object *, string | mixed *, ...);
mixed evaluate _evaluate(mixed, ...);
object this_object _this_object();
int to_int _to_int(string | float | int OR_BUFFER);
float to_float _to_float(string | float | int);
buffer to_buffer _to_buffer(string | buffer | mixed *);
object clone_object _new(string, ...);

function bind(function, object);
object this_player(int default: 0);
object this_interactive this_player(int default: 1);
object this_user this_player(int default: 0);
mixed previous_object(int default: 0);
object *all_previous_objects previous_object(int default: -1);
mixed *call_stack(int default: 0);
int sizeof(mixed);
int strlen sizeof(string);
void destruct(object default: F__THIS_OBJECT);
string file_name(object default: F__THIS_OBJECT);
string capitalize(string);
string *explode(string, string);
string *explode_reversible(string, string);
mixed implode(mixed *, string | function, void | mixed);

/* classic form: call_out(fn, delay, args...) -> handle. With NO callback --
   call_out(delay) -- returns a PROMISE fulfilled when the delay elapses
   (issue #1319); the delay's position moves, so both forms' later args are
   validated in int_call_out() rather than here. */
mixed call_out(int | float | string | function, ...);
mixed call_out_walltime(int | float | string | function, ...);
mixed *call_out_info();
int find_call_out(int | string);
int remove_call_out(int | void | string);

int member_array(mixed, string | mixed *, void | int, void | int);
int input_to(string | function, ...);
int random(int);
int secure_random(int);
void defer(function);

#ifndef NO_ENVIRONMENT
object environment(void | object);
object *all_inventory(object default: F__THIS_OBJECT);
object *deep_inventory(object | object * | function, void | function default: F__THIS_OBJECT);
object first_inventory(object | string default: F__THIS_OBJECT);
object next_inventory(object default: F__THIS_OBJECT);
void say(string, void | object | object *);
void tell_room(object | string, string | object | int | float, void | object | object *);
object present(object | string, void | object);
void move_object(object | string);
#endif

#ifndef NO_ADD_ACTION
void add_action(string | function, string | string *, void | int);
string query_verb();
int command(string);
int remove_action(string | function, string);
int living(object default: F__THIS_OBJECT);
mixed *commands();
void disable_commands();
void enable_commands(int default: 0);
void set_living_name(string);
object *livings();
object find_living(string);
object find_player(string);
void notify_fail(string | function);
#else
void set_this_player(object | int);
void set_this_user set_this_player(object | int);
#endif

string lower_case(string);
string replace_string(string, string, string, int | void, int | void);
int restore_object(string, void | int);
mixed save_object(string | int | void, void | int);
string save_variable(mixed);
mixed restore_variable(string);
object* users();
mixed *get_dir(string, int default: 0);
int strsrch(string, string | int, int default: 0);
void set_notify_destruct(int);
int query_notify_destruct(object default: F__THIS_OBJECT);

/* communication functions */

void write(mixed);
void tell_object(object, string);
void shout(string);
void receive(string OR_BUFFER);
void message(mixed, mixed, string | string * | object | object *,
             void | object | object *);

/* the find_* functions */

object find_object(string, int default: 0);
object load_object find_object(string, int default: 1);

/* mapping functions */

mapping allocate_mapping(int | mixed *, void | mixed);
mixed *values(mapping);
mixed *keys(mapping);
void map_delete(mapping, mixed);

mixed match_path(mapping, string);

/* all the *p() type functions */

int clonep(mixed default: F__THIS_OBJECT);
int intp(mixed);
int undefinedp(mixed);
int nullp undefinedp(mixed);
int floatp(mixed);
int stringp(mixed);
int virtualp(object default: F__THIS_OBJECT);
int functionp(mixed);
int pointerp(mixed);
int arrayp pointerp(mixed);
int objectp(mixed);
int classp(mixed);
string typeof(mixed);

int bufferp(mixed);
buffer allocate_buffer(int);

int inherits(string, object default: F__THIS_OBJECT);
void replace_program(string);

mixed regexp(string | string *, string, void | int);
mixed *reg_assoc(string, string *, mixed *, mixed | void);
mixed *allocate(int, void | mixed);


/* 32-bit cyclic redundancy code - see crc32.c and crctab.h */
int crc32(string OR_BUFFER);

/* commands operating on files */

mixed read_buffer(string | buffer, void | int, void | int);
int write_buffer(string | buffer, int, string | buffer | int);
int write_file(string, string, int default:0);
int rename(string, string);
int write_bytes(string, int, string);

int file_size(string);
string read_bytes(string, void | int, void | int);
string read_file(string, void | int, void | int);
int cp(string, string);
#ifndef _WIN32
int link(string, string);
#endif
int mkdir(string);
int rm(string);
int rmdir(string);

/* the bit string functions */

string clear_bit(string, int);
int test_bit(string, int);
string set_bit(string, int);
int next_bit(string, int);

string crypt(string, string | int);
string oldcrypt(string, string | int);


int time();
string strftime(string, int);
int strptime(string, string);
string ctime(int | void);
mixed *localtime(int);

int exec(object, object);
string function_exists(string, void | object, void | int);
object *objects(void | string | function);
string query_host_name();
int query_idle(object);
string query_ip_name(void | object);
string query_ip_number(void | object);
#ifndef NO_SNOOP
object snoop(object, void | object);
object query_snoop(object);
object query_snooping(object);
#endif
void set_heart_beat(int);
int query_heart_beat(object default:F__THIS_OBJECT);
void set_hide(int);

#ifndef NO_RESETS
void set_reset(object, void | int);
int request_clean_up(object default: F__THIS_OBJECT);
void set_clean_up(object, void | int);
#endif

#ifndef NO_SHADOWS
object shadow(object, int default: 1);
object query_shadowing(object);
#endif
mixed *sort_array(mixed *, int | string | function, ...);
void throw(mixed);
mixed *unique_array(mixed *, string | function, void | mixed);
mapping unique_mapping(mixed *, string | function, ...);
string *deep_inherit_list(object default:F__THIS_OBJECT);
string *shallow_inherit_list(object default:F__THIS_OBJECT);
string *inherit_list shallow_inherit_list(object default:F__THIS_OBJECT);
string *include_list(object default:F__THIS_OBJECT);
void printf(string, ...);
string sprintf(string, ...);
int mapp(mixed);
mixed *stat(string, int default: 0);

/*
 * Object properties
 */
int interactive(object default:F__THIS_OBJECT);
int has_mxp(object default:F__THIS_OBJECT);
int has_zmp(object default:F__THIS_OBJECT);
void send_zmp(string, string *);
int has_gmcp(object default:F__THIS_OBJECT);
void send_gmcp(string);
int has_msp(object default:F__THIS_OBJECT);
int has_msdp(object default:F__THIS_OBJECT);
/* update to allow sending other values */
void send_msdp_variable(string, string | float | int OR_BUFFER);
string in_edit(object default:F__THIS_OBJECT);
int in_input(object default:F__THIS_OBJECT);
int userp(object);

#ifndef NO_WIZARDS
void enable_wizard();
void disable_wizard();
int wizardp(object);
#endif

object master();

/*
 * various mudlib statistics
 */
int memory_info(object | void);

/* Runtime configs */
mixed get_config(int);
void set_config(int, mixed);

#ifdef PRIVS
/* privledge functions */
string query_privs(object default:F__THIS_OBJECT);
void set_privs(object, int | string);
#endif                          /* PRIVS */

int get_char(string | function, ...);
object *children(string);

void reload_object(object);
int recompile_object(object);

void error(string);
int uptime();
int strcmp(string, string);

mapping rusage();

void flush_messages(void | object);

#ifdef OLD_ED
void ed(string | void, string | int | void, string | int | void, int | void, int | void);
#else
string ed_start(string | void, int | void, int | void);
string ed_cmd(string);
int query_ed_mode();
#endif

string cache_stats();
mixed filter(string | mixed * | mapping, string | function, ...);
mixed filter_array filter(mixed *, string | function, ...);
mapping filter_mapping filter(mapping, string | function, ...);

mixed map(string | mapping | mixed *, string | function, ...);
mapping map_mapping map(mapping, string | function, ...);
mixed *map_array map(mixed *, string | function, ...);
/*
 * parser 'magic' functions, turned into efuns
 */
string malloc_status();
string mud_status(int default: 0);
void dumpallobj(string | void);

string dump_file_descriptors();
string query_load_average();

#ifndef NO_LIGHT
/* set_light should die a dark death */
int set_light(int);
#endif

string origin();

/* the infrequently used functions */

int reclaim_objects();

int set_eval_limit(int);
int reset_eval_cost set_eval_limit(int default: 0);
int eval_cost set_eval_limit(int default: -1);
int max_eval_cost set_eval_limit(int default: 1);

void set_debug_level(int | string);
mapping debug_levels();
void clear_debug_level(string);

#ifdef PROFILE_FUNCTIONS
mapping *function_profile(object default:F__THIS_OBJECT);
#endif

int resolve(string, string | function);
string set_encoding(string | void);
string query_encoding();
string string_decode(buffer, string);
buffer string_encode(string, string);
buffer buffer_transcode(buffer, string, string);

void act_mxp();
void request_term_type();
void start_request_term_type();
void request_term_size(void | int);
void telnet_nop();
void telnet_ga();
void telnet_msp_oob(string);

/* shutdown is at the end because it is only called once per boot cycle :) */
void shutdown(void | int);
// Get current LPC stacktrace
mixed* dump_trace();
// Get display width of given string
int strwidth(string);

// start to collect tracing data
void trace_start(string, int default: 10);
// stop to collect tracing data right away.
void trace_end();

// return highest resolution clock in platform dependent unit
int perf_counter_ns();
// Return nanosecond time
int time_ns();

mixed *sys_network_ports();

/* native promises (issue #1319 phase 1) */
promise promise_create();
void promise_resolve(promise, void | mixed);
void promise_reject(promise, void | mixed);
promise promise_then(promise, void | function, void | function);
promise promise_catch(promise, function);
int promise_status(promise);
mixed promise_result(promise);
/* the *p() type test for T_PROMISE; `mixed`, not `promise`, because the
   whole point is to ask about a value whose type is not known statically */
int promisep(mixed);
/* combinators over an array of promises; a non-promise element counts as
   already fulfilled with itself, so map() output can be passed straight in */
promise promise_all(mixed *);
promise promise_any(mixed *);
promise promise_race(mixed *);
promise promise_all_settled(mixed *);
/* ask an async function body to give up: its next await raises. Returns 1 if
   a cancellation was armed, 0 if there was nothing left to cancel. */
int promise_cancel(promise);
/* pending suspended async function frames, most recently parked last */
mixed async_info(int default: 0);
/* pending promises by creating object; like call_out_info(), a listing only */
mapping *promise_info();
/* a promise fulfilled on the next pass of the event loop, after the driver
   has polled sockets and fired due timers -- `await async_yield();` is the
   cooperative preemption point for a long async function */
promise async_yield();
#ifndef __EMSCRIPTEN__
/* No TLS on the wasm target: the browser terminates TLS long before
 * bytes reach the driver, so the efun does not exist there. (The
 * fullspec is preprocessed with the TARGET compiler, so this works.) */
void sys_reload_tls(int);
#endif
