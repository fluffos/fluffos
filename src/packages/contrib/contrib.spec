#ifndef NO_SHADOWS
int remove_shadow(object);
#endif
#ifndef NO_ADD_ACTION
mixed query_notify_fail();
object *named_livings();
#endif
#if 0
void set_prompt(string, void | object);
#endif
mixed copy(mixed);
mixed *functions(object, int default: 0);
mixed *variables(object, int default: 0);
object *heart_beats();
string terminal_colour(string, mapping, int | void, int | void);
string pluralize(string);
void update_pluralize(mapping | string, string | void);
int file_length(string);
string upper_case(string);
int replaceable(object, void | string *);
mapping program_info(void | object);
void store_variable(string, mixed, object | void);
mixed fetch_variable(string, object | void);
int remove_interactive(object);
int query_ip_port(void | object);
string zonetime(string, int);
int is_daylight_savings_time(string, int);
int zone_offset(string, int);
string *zone_names();
void debug_message(string);
object function_owner(function);
string repeat_string(string, int);
mapping memory_summary();
string query_replaced_program(void | object);
mapping network_stats();
int real_time();
#ifdef PACKAGE_COMPRESS
int compressedp(object);
#endif
void event(object | object *, string, ...);
string query_num(int, int default:0);
string base_name(string | object default: F__THIS_OBJECT);
object *get_garbage();
int num_classes(object);
mixed assemble_class(mixed *);
mixed *disassemble_class(mixed);
mixed fetch_class_member(mixed, int);
mixed store_class_member(mixed, int, mixed);
mixed *shuffle(mixed *);
mixed element_of(mixed *);
mixed max(mixed *, int default:0);
mixed min(mixed *, int default:0);
mixed abs(int | float);
int roll_MdN(int, int, int default:0);
int string_difference(string, string);
int query_charmode(object);
int remove_charmode(object);
int remove_get_char(object);
int send_nullbyte(object);
void restore_from_string(string, int default:0);
mixed *classes(object, int default : 0);
int test_load(string);
string get_os_env(string);
int set_os_env(string, string | void);

/*
 * Reference-loop (cycle) introspection -- see cycles.cc and
 * docs/concepts/general/reference_loops.md.
 */
int has_cycle(mixed);
string *find_cycles(mixed);
int break_cycles(mixed);
