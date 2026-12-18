#include "user.h"
#define LEN_SESSION 16

struct _session
{
     t_user* logged_in_user;
     time_t start_time;
     char session_id[LEN_SESSION];
} typedef t_session;

t_session* create_session(); // returns session id
void destroy_session(t_session* session);
t_session* get_session_by_id(const char* session_id);
int is_valid_session(const char *session_id);
void print_sessions();
int add_session(t_session* session);
void generate_session_id(char *buffer);
void print_session(t_session *sess);
void session_assign_user(t_session *session, t_user *user);