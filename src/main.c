
#define GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <pthread.h>

#include <sys/types.h>
#include <sys/wait.h>

#include "logger.h"
#include "userlist.h"
#include "user.h"
#include "sock.h"
#include "func.h"
#include "http.h"
#include "console_server.h"

#define MODE_SERVER 1
#define MODE_CONSOLE 2
#define MODE_HTTP 3
#define MODE_TLS 4

struct handler {
    int (*start_op)( void (*handle_conn_func)() );
    int (*read_op)(void);
    int (*write_op)(void); 
    int (*stop_op)(void); 
    int (*handle_client)(void); 
} 
typedef t_hander;

int nop(){};

int
main(int argc, char** argv)
{
    int mode = -1;
    t_hander server;



    if(argc == 2 && strncmp("server", argv[1], 6) == 0)
    {
        mode = MODE_SERVER;
        server.start_op = &start_server;
        server.stop_op  = &stop_server;
    }
    else if(argc == 2 && strncmp("console", argv[1], 7) == 0)
    {
        mode = MODE_CONSOLE;
    }
    else if(argc == 2 && strncmp("http", argv[1], 4) == 0)
    {
        mode = MODE_HTTP;
        server.start_op = &http_server2;
        server.stop_op  = &nop;
    }
    else if(argc == 2 && strncmp("tls", argv[1], 3) == 0)
    {
        mode = MODE_TLS;
    }
    else
    {
	printf("%s console\n", argv[0]);
	printf("%s server\n", argv[0]);
	printf("%s http\n", argv[0]);
    printf("%s tls\n", argv[0]);
	exit(1);
    }

    //server.handle_client = *handle_client;

    assert(mode != -1);
    printf("starting up (pid %d)\n", getpid());
    setbuf(stdout, NULL); // unbuffered stdout
    init_userlist();
    read_list("userlist");

    server.start_op(&handle_client);
    server.stop_op();
    /*
    switch(mode)
    {
       case MODE_SERVER:
          start_server(&handle_client);
          stop_server();
          break;
        case MODE_TLS:
          start_server(&handle_client);
          stop_server();
          break;
       case MODE_CONSOLE:
          handle_client();
          break;
       case MODE_HTTP:
	      pthread_attr_t attr;
	      pthread_attr_init(&attr);
	      pthread_attr_setguardsize(&attr, 0);
          pthread_t t;
          pthread_create(&t, &attr, &http_server, NULL);
          pthread_detach(t);
          handle_client();
	  http_server(NULL);
          break;
       default:
	  printf("error\n");
	  exit(2);
	  break;
    }
    */

    return 0;
}
