void ws_loop(int fd);
int send_all(int fd, const void *buf, size_t len);
int ws_handshake(int fd, const char *req);