/*
 * comm.h -- definitions and prototypes for comm.c
 *
 */

#ifndef COMM_H
#define COMM_H

#include "net/net_compat.h"

/*
 * This macro is for testing whether ip is still valid, since many
 * functions call LPC code, which could otherwise use
 * enable_commands(), set_this_player(), or destruct() to cause
 * all hell to break loose by changing or dangling command_giver
 * or command_giver->interactive.  It also saves us a few dereferences
 * since we know we can trust ip, and also increases code readability.
 *
 * Basically, this should be used as follows:
 *
 * (1) when using command_giver:
 *     set a variable named ip to command_giver->interactive at a point
 *     when you know it is valid.  Then, after a call that might have
 *     called LPC code, check IP_VALID(command_giver), or use
 *     VALIDATE_IP.
 * (2) some other object:
 *     set a variable named ip to ob->interactive, and save ob somewhere;
 *     or if you are just dealing with an ip as input, save ip->ob somewhere.
 *     After calling LPC code, check IP_VALID(ob), or use VALIDATE_IP.
 *
 * Yes, I know VALIDATE_IP uses a goto.  It's due to C's lack of proper
 * exception handling.  Only use it in subroutines that are set up
 * for it (i.e. define a failure label, and are set up to deal with
 * branching to it from arbitrary points).
 */
#define IP_VALID(ip, ob) ((ob) && (ip) && (ob)->interactive == (ip))
#define VALIDATE_IP(ip, ob) \
  if (!IP_VALID(ip, ob)) goto failure

/*
 * Input processing and connection events can't use IP_VALID: they hold the
 * ip itself, not an object, and libtelnet is still walking ip->telnet when
 * an apply or hook returns into it. Run such code inside an
 * InteractiveScope instead. While any scope is open, remove_interactive()
 * still closes the connection and detaches the object, but leaves the
 * struct, its telnet handle and its object reference for the outermost
 * scope to free on exit -- the way a destructed object outlives destruct()
 * until the next sweep. After any call that can run LPC, stop if
 * conn_closing(ip).
 */
class InteractiveScope {
 public:
  InteractiveScope();
  ~InteractiveScope();
  InteractiveScope(const InteractiveScope&) = delete;
  InteractiveScope& operator=(const InteractiveScope&) = delete;
};

/*
 * comm.c
 */

void add_vmessage(struct object_t*, const char*, ...);
void add_message(struct object_t*, const char*, int);
bool init_user_conn();
void shutdown_external_ports();
void set_prompt(const char*);
int process_user_command(struct interactive_t*);
void comm_run_scheduled_command(struct interactive_t*);
int set_call(struct object_t*, struct sentence_t*, int);
int comm_cancel_input_to(struct interactive_t* ip);
void comm_reset_apply_cache(struct interactive_t* ip);
void remove_interactive(struct object_t*, int);
void conn_close(interactive_t* ip);
void comm_enter_charmode(struct interactive_t* ip);
void comm_leave_charmode(struct interactive_t* ip);
void comm_remove_charmode(struct interactive_t* ip);

int flush_message(struct interactive_t*);
void flush_message_all();

int query_idle(struct object_t*);
#ifndef NO_SNOOP
int new_set_snoop(struct object_t*, struct object_t*);
struct object_t* query_snoop(struct object_t*);
struct object_t* query_snooping(struct object_t*);
void comm_detach_snooper(struct object_t* by);
void comm_detach_snooped(struct interactive_t* ip);
void comm_snoop_on_exec(struct object_t* to, struct object_t* from);
#endif

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_iptable(void);
#endif

const char* sockaddr_to_string(const sockaddr* addr, ev_socklen_t len);

void on_user_logon(interactive_t*);

int cmd_in_buf(interactive_t* ip);
void on_user_input(interactive_t* ip, const char* data, size_t len);
size_t comm_reserve_input_space(interactive_t* ip, size_t min_space);
void comm_text_received(interactive_t* ip, const char* data, size_t len);
void comm_ascii_received(interactive_t* ip, const char* data, size_t len);
void comm_telnet_received(interactive_t* ip, const char* data, size_t len);

#endif /* COMM_H */
