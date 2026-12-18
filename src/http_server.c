
// http_server.c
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
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <openssl/buffer.h>
#include <errno.h>
#include <sys/stat.h>

#define PORT 80
#define BUF_SIZE 4096
#define LEN_SESSION 16

#include "ws_server.h"
#include "func.h"
#include "logger.h"
#include "runr.h"

pthread_key_t thread_current_session;

char hex_to_char(char high, char low) {
    int hi = (isdigit(high)) ? high - '0' : tolower(high) - 'a' + 10;
    int lo = (isdigit(low)) ? low - '0' : tolower(low) - 'a' + 10;
    return (hi << 4) | lo;
}

// In-place decoding
void url_decode(char *src) {
    char *dst = src;
    while (*src) {
        if (*src == '%' && isxdigit(src[1]) && isxdigit(src[2])) {
            *dst++ = hex_to_char(src[1], src[2]);
            src += 3;
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
}

// Parse value from form data: key1=val1&key2=val2
int get_form_value(const char *body, const char *key, char* value) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "%s=", key);
    char *start = strstr(body, pattern);
    if (!start) return -1;
    start += strlen(pattern);
    char *end = strchr(start, '&'); // search until the next value
    if (!end) end = strchr(start, '\0'); // or the end
    int len = end - start;
    if (len > 255) len = 255;
    strncpy(value, start, len); // copy the value after '='
    value[len] = '\0';
    url_decode(value);
    return 0;
}

char* read_file(const char *filename, size_t *size) {
    FILE *f = fopen(filename, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    char *buf = malloc(len + 1);
    if (!buf) { fclose(f); return NULL; }
    fread(buf, 1, len, f);
    buf[len] = '\0';
    fclose(f);
    if (size) *size = len;
    return buf;
}

char *base64_encode(const unsigned char *input, int length) {
    BIO *bmem = NULL, *b64 = NULL;
    BUF_MEM *bptr;

    b64 = BIO_new(BIO_f_base64());
    bmem = BIO_new(BIO_s_mem());
    b64 = BIO_push(b64, bmem);

    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO_write(b64, input, length);
    BIO_flush(b64);
    BIO_get_mem_ptr(b64, &bptr);

    char *buff = (char *)malloc(bptr->length + 1);
    memcpy(buff, bptr->data, bptr->length);
    buff[bptr->length] = 0;

    BIO_free_all(b64);
    return buff;
}

char *
generate_accept_key(const char *client_key) {
    const char *magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char combined[256];
    unsigned char hash[SHA_DIGEST_LENGTH];

    snprintf(combined, sizeof(combined), "%s%s", client_key, magic);
    SHA1((unsigned char *)combined, strlen(combined), hash);

    return base64_encode(hash, SHA_DIGEST_LENGTH);
}

#define SHA_DIGEST_LENGTH 128
int
response_ws(int client_sock, char* req)
{
    char client_key[128];
    char *start = strstr(req, "Sec-WebSocket-Key:");
    if (!start) 
	    return 1;

    start += strlen("Sec-WebSocket-Key:");
    while (*start == ' ') start++;          // skip spaces

    char *end = strstr(start, "\r\n");
    strncpy(client_key, start, end - start);
    client_key[end - start] = '\0';
    fprintf(stderr, "Websocket key '%s'", client_key);
    char *accept_key = generate_accept_key(client_key);

    char resp[512];
    snprintf(resp, sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n",
        accept_key);
    fprintf(stderr, "%s", resp);

    send(client_sock, resp, strlen(resp), 0);
    close(client_sock);
}

int 
handle_login(t_session *sess, const char *body) {
    char username[32];
    char password[32]; 
    get_form_value(body, "username", username);
    get_form_value(body, "password", password);
    char* session_id;
    //t_session *sess = pthread_getspecific(thread_current_session);
    LOG("login attempt");
    return login(sess, username, password);        
}

int 
handle_register(int client_sock, const char *body) {
    char username[32];
    char password[32]; 
    get_form_value(body, "username", username);
    get_form_value(body, "password", password);

    LOG("register user");
    return create_user(username, password);
}

int
header_value(char *c, const char *name, char* out, size_t out_sz)
{
    // DEBUG fprintf(stderr, "xxx=%s\n---\n", c);
    // go
    while (*c) 
    {
        while (*c == ' ' || *c == ';') c++;    // fast forward to next value // fast forward to next value
					       // skip whitespaces
        if (!strncmp(c, name, strlen(name)) && // is it the name we are looking for
	    c[strlen(name)] == '=')            // and separated with a equal sign '='
	{
            c += strlen(name) + 1;             // move pointer to the first char after '=', the value
            size_t n = strcspn(c, ";\r\n");    // pos of the termination symbols
            if (n >= out_sz)
		    n = out_sz - 1;
            //fprintf(stderr, "value found %s\n", out);
            memcpy(out, c, n);                 // copy the value
            out[n] = 0;                        // terminate the value with a \0
            return 0;                          // SUCCESS
        }
        c = strchr(c, ';');                    // next value split by ';'
        if (!c) break;                         // done
    }
    return -1;                                 // FAIL
}

char*
seek_header(char* req, char *header_name)
{
    /*
    GET /home.html HTTP/1.1
    Host: developer.mozilla.org
    Cookie: name=value; name2=value2; name3=value3
    Connection: upgrade
    Upgrade: example/1, foo/2
    */
    char tmp_search[255] = {0};
    snprintf(tmp_search, sizeof(tmp_search), "%s:", header_name);
    char *c = strstr(req, tmp_search);
    if (!c) 
        return NULL;
    c += strlen(header_name) + 1;
    return c; // return the position of the value after the header name in the buffer
}

int 
parse_cookie(char *req, char *name, char *out, size_t out_sz)
{
    // Cookie: name=value
    // Cookie: name=value; name2=value2; name3=value3
    char *c;
    c = seek_header(req, "Cookie");
    if(!c) return -1;
    return header_value(c, "session", out, out_sz);
}

t_session*
check_session_cookie(char* req)
{
    char session_id[LEN_SESSION];
    int size = -1;

    if(parse_cookie(req, "session", session_id, size) == -1)
    {
        LOG("no session cookie found.");
	    return NULL;
    }
    
    fprintf(stderr, 
            "cookie session_id=%s\n", 
		    session_id);

    t_session* sess = get_session_by_id(session_id);
    if(sess == NULL) 
    {
        LOG("session not found");
	    return NULL;
    }
    
    fprintf(stderr, "Session %s\n", 
                    sess->session_id);

    return sess;
}

void 
handle_run(int client_sock, const char *body) {
    LOG("run command request");
    char command[255];
    char cmd_output[4096*10] = {0};
    get_form_value(body, "command", command);
    fprintf(stderr, "command=%s\n", command);
    FILE *fp = popen(command, "r");
    if (fp)
    {
        fread(cmd_output, 1, sizeof(cmd_output) - 1, fp);
        pclose(fp);
    }

    LOG("command finished creating response");
    char response[4096*10+512] = {0};
    snprintf(response, sizeof(response),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n%s", 
	cmd_output);
    send(client_sock, response, strlen(response), 0);
    close(client_sock);
}

int
is_logged_in(t_session *sess)
{
    //t_session *sess = check_session_cookie(buffer);
    //t_session *sess = pthread_getspecific(thread_current_session);

    if (sess != NULL &&  
        sess->logged_in_user != NULL) 
    {
	    return 1;
    } else {
        return 0;
    }
}

void 
http_respond(int client_sock, const char *status, const char *ctype, 
             const char *body)
{
    char hdr[256];
    size_t blen = strlen(body);
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        status, ctype, blen);
    send_all(client_sock, hdr, (size_t)n);
    send_all(client_sock, body, blen);
}

void 
http_respond_file(int client_sock, const char *status, const char *ctype, 
    const char *file_path)
{
    size_t size = 0;
    char *file_contents = read_file(file_path, &size);
    http_respond(client_sock, status, ctype, file_contents);
}

#define MAX_HEADER 8192

void* 
handle_http_client(void *arg) {
    int client_sock = *(int *)arg;
    size_t size = 0;
    char req[8192 + 1];
    size_t used = 0;
    //free(arg);

    //char buffer[BUF_SIZE] = {0};
    //read(client_sock, buffer, BUF_SIZE - 1); // maybe too small
    /* Read until end of headers. */
    for (;;) {
        if (used == 8192) {
            http_respond(client_sock, "431 Request Header Fields Too Large", "text/plain", "Too large\n");
            goto done;
        }
        ssize_t n = recv(client_sock, req + used, MAX_HEADER - used, 0);
        if (n < 0 && errno == 4) continue;  //EINTR=4
        if (n <= 0) goto done;
        used += (size_t)n;
        req[used] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }

    char file_path[1024];
    char method[16], path[1024];
    char response[1024];
        
    if (sscanf(req, "%15s %1023s", method, path) != 2) {
        http_respond(client_sock, "400 Bad Request", "text/plain", "Bad request\n");
        goto done;
    }
    char *q = strchr(path, '?');
    if (q) *q = '\0';
        fprintf(stderr, "method '%s' path '%s'\n",
		    method,
		    path);

    // session handling
    t_session *sess = check_session_cookie(req);
    if(!sess) {
        LOG("assiging new session");
        sess = create_session();
        fprintf(stderr, 
            "generated session id %s\n",
		    sess->session_id);
        add_session(sess);
        // set cookie
        snprintf(response,
            sizeof(response),
            "200 OK\r\n" //             "Location: /\r\n"
            "Set-Cookie: session=%s; Path=/; HttpOnly;", 
            sess->session_id);
        http_respond_file(client_sock, response, "text/html", "res/login.html");
        goto done;
    }
    
    if(strcmp(method, "GET")==0)
    {
	    if (strcmp(path, "/") == 0)  // match location
	    {	
            LOG("GET index");
            http_respond_file(client_sock, "200 OK", "text/html", "res/index.html");
            goto done;
        }
	    else if (strcmp(path, "/ws") == 0)
	    {
            LOG("WS upgrade");
            if(is_logged_in(sess) == -1)
            {
                http_respond(client_sock, "HTTP/1.1 403 Forbidden", "text/html", "Invalid session");
                goto done;
            }     
            pthread_setspecific(thread_current_session, sess);
            // run the protocol upgrade, then keep thread open for ws_loop
            if (ws_handshake(client_sock, req) == 0) 
            {
                /*
                int pid;
                pid = fork();
                if(pid < 0) {
                    printf("fork error");
                    goto done;
                } else if (pid == 0) { // child
                    puts("new child");
                    
                    // ...
                    
                    exit(0);
                } else { // parent 
                    while (waitpid(-1, NULL, WNOHANG) > 0);
                    goto done;
                }
                */
                t_runr_args runr_args;
                runr_args.id = sess->logged_in_user->id;
                runr_args.gid = sess->logged_in_user->gid;
                strncpy(runr_args.name, sess->logged_in_user->name, sizeof(runr_args.name));
                runr_droppriv_lite(&runr_args);
                
                printf("[fd %d] websocket opened\n", client_sock);
                fflush(stdout);
                ws_loop(client_sock);
                printf("[fd %d] websocket closed\n", client_sock);
                fflush(stdout);
            }
        }
        else if (strcmp(path, "/login") == 0)
	    {
            LOG("GET /login");
            http_respond_file(client_sock, "200 OK", "text/html", "res/login.html");
            goto done;
        }
        /*else if (strcmp(path, "/run") == 0)
        {
            LOG("GET /run");
            http_respond_file(client_sock, "200 OK", "text/html", "res/run_ws.html");
            return NULL;
        }*/
        else if (strncmp(path, "/static/", 8) == 0)
        {
            int file_path_size = 0;
            LOG("GET /static");
            snprintf(file_path, sizeof(file_path), "res/%s.html", path+8);
            fprintf(stderr, "test %s\n", file_path);
            struct stat st;
            if (stat(file_path, &st) != 0 || !S_ISREG(st.st_mode))
            {
                http_respond(client_sock, "404 not found", "text/html", "");
            } else {
                http_respond_file(client_sock, "200 OK", "text/html", file_path);
            }
            goto done;
        }
        else if (strncmp(path, "/api/", 5) == 0)
        {
            if(strcmp(path+5, "status") == 0)
            {
                LOG("GET /status");
                if(is_logged_in(sess))
                {
                    http_respond(client_sock, "200 OK", "text/html", "ok");
                } else {
                    http_respond(client_sock, "HTTP/1.1 403 Forbidden", "text/html", "Invalid session");
                }               
                goto done;
            }
        } 
        else // no matching location
        {  
            http_respond(client_sock, "404 Not Found", "text/plain", "Not found\n");
            goto done;
        }
    }
    else if(strcmp(method, "POST")==0)
    {
        // isolate body from request
        char *body = strstr(req, "\r\n\r\n");
        if (body) body += 4;

        // must be in root for login otherwise the cookie is scoped to /api
        if (strcmp(path, "/login") == 0) {
            if(handle_login(sess, body) != -1) {
                http_respond(client_sock, "200 OK", "text/plain", "authentication successful");
            } else { // error
                http_respond(client_sock, "401 Unauthorized", "text/plain", "Auth failed");
            }
            goto done;
        }
        else if (strncmp(path, "/api/", 5) == 0)
        { 
            // /api/* context
            if(strcmp(path+5, "register") == 0)
            {
                if (handle_register(client_sock, body) == -1)
                {
                    // error 
                    http_respond(client_sock, "500 server error", "text/plain", "");
                } else {
                    // success
                    http_respond(client_sock, "200 OK", "text/plain", "registered seccessfully");
                }
                goto done;
            }/*
            else if (strcmp(path+5, "run") == 0) 
            {
	            if(auth_or_forbidden(client_sock, req))
                    return NULL;
            	handle_run(client_sock, body);
            }*/
        }
    }
    else // no matchin method
    {
        // not found, no route
        LOG("default route");
        http_respond(client_sock, "HTTP/1.1 404 Not Found", "text/html", "");
    }
done:
    close(client_sock);
    return NULL;
}

void
handle_forked(int server_fd, int new_socket)
{
    int pid;
    pid = fork();
    if(pid < 0) {
        printf("fork error");
        return;
    } else if (pid == 0) { // child
        puts("new child");
        // redirect stdin/stdout/stderr to the socket
        close(server_fd);
        //dup2(*new_socket, STDIN_FILENO);
        //dup2(*new_socket, STDOUT_FILENO);
        //dup2(*new_socket, STDERR_FILENO);
        //close(*new_socket);
        int *pclient = malloc(sizeof(int));
        *pclient = new_socket;
        handle_http_client(pclient);
        //handle_conn_func();
        //fclose(stdin);
        //fclose(stdout);
        //fclose(stderr);
        //shutdown(new_socket, SHUT_WR);
        //close(new_socket);
        exit(0);
    } else { // parent 
        close(new_socket);
        // Optionally, clean up zombie processes
        while (waitpid(-1, NULL, WNOHANG) > 0);
    }
	
}

void
handle_threaded(int *new_socket)
{
    int *pclient = malloc(sizeof(int));
    *pclient = *new_socket;
    pthread_t t;
    pthread_create(&t, NULL, handle_http_client, pclient);
    pthread_key_create(&thread_current_session, NULL);
    pthread_detach(t);
}

void *
http_server(void *arg) {
    srand(time(NULL));
    int server_fd, new_socket;
    struct sockaddr_in address;
    socklen_t addrlen = sizeof(address);

    // bind port 80
    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(PORT);
    bind(server_fd, (struct sockaddr *)&address, sizeof(address));
    listen(server_fd, 10);

    printf("Server running on port %d...\n", PORT);

    // process clients
    while (1) {
        new_socket = accept(server_fd, (struct sockaddr *)&address, &addrlen);
        handle_threaded(&new_socket);
        //handle_forked(server_fd, new_socket);
    }
    //shutdown(server_fd);
    close(server_fd);
}

int 
http_server2(void (*handle_conn_func)())
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setguardsize(&attr, 0);
    pthread_t t;
    pthread_create(&t, &attr, &http_server, NULL);
    pthread_detach(t);
    //handle_client();
    handle_conn_func();
}

