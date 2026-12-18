
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <time.h>
#include <ctype.h>

#include "session.h"
#include "logger.h"
#define MAX_SESSIONS 100

static t_session* sessions[MAX_SESSIONS] = {0};

static pthread_mutex_t session_mutex = PTHREAD_MUTEX_INITIALIZER;
static int session_count = 0;

t_session* 
create_session() // without a user (logged_in_user=NULL)
{
    char session_id[LEN_SESSION];

    t_session* tmp_session = (t_session *)malloc(sizeof(t_session));
    tmp_session->logged_in_user = NULL;
    tmp_session->start_time = time(0); // TODO time
    generate_session_id(tmp_session->session_id);
    //strncpy(sessions[session_count]->session_id, session_id, LEN_SESSION-1);

    return tmp_session;
}

void 
generate_session_id(char *buffer) 
{
    const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (size_t i = 0; i < LEN_SESSION - 1; ++i) {
        buffer[i] = charset[rand() % (sizeof(charset) - 1)];
    }
    buffer[LEN_SESSION - 1] = '\0';
}

int
add_session(t_session* session)
{
    int sessions_active = 0;
    pthread_mutex_lock(&session_mutex);
    for(int i=0; i<MAX_SESSIONS;i++)
    {
        if(sessions[i] == NULL)
        {
            sessions[i] = session;
            break;
        }
        sessions_active++;
    } // TODO what if we hit max?
    pthread_mutex_unlock(&session_mutex);
    return sessions_active;
}

t_session* 
get_session_by_id(const char* session_id)
{
    t_session* session = NULL;
    int i;

    pthread_mutex_lock(&session_mutex);
    for (i=0; i<MAX_SESSIONS; i++) 
    {
	    if(sessions[i] == NULL) 
		    continue;

        if (strncmp(sessions[i]->session_id, 
                    session_id, LEN_SESSION) == 0)
        {
            break; // found it
        }
    }
    pthread_mutex_unlock(&session_mutex);
    return sessions[i];
}

void 
destroy_session(t_session* session)
{
    pthread_mutex_lock(&session_mutex);
    for (int i = 0; i < MAX_SESSIONS; i++) 
    {
	    if(sessions[i] == NULL) 
		    continue;

        if (strncmp(sessions[i]->session_id, 
                    session->session_id, LEN_SESSION) == 0) 
        {
            free(session);
            session = NULL;
            break; // finish with mutex
        }
    }
    pthread_mutex_unlock(&session_mutex);
}

int 
is_valid_session(const char *session_id) 
{
    return get_session_by_id(session_id) != NULL;
}

void
print_session(t_session *sess)
{
    t_user *user = sess->logged_in_user;
    if(user == NULL) // anonymous session 
    {
        fprintf(stdout, 
                "sess %s anonymous session\n",  
                sess->session_id);

    } 
    else // user logged in
    {
        fprintf(stdout, "sess %s user: %s (%d)\n",  
                sess->session_id,
                user->name,
                user->id);
    }
}

void
print_sessions()
{
    for (int i=0; i<MAX_SESSIONS; i++) 
    {
        if(sessions[i] == NULL) // skip empty
            continue;

        print_session(sessions[i]);
    }
}

void
session_assign_user(t_session *session, t_user *user)
{
    pthread_mutex_lock(&session_mutex);
    session->logged_in_user = user;
    pthread_mutex_unlock(&session_mutex);
}