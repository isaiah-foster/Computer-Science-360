/*
 * proxy.c - A simple HTTP web proxy
 *
 * The proxy listens on the port given on the command line. For each client
 * connection it reads one HTTP GET request, forwards it to the end server as
 * an HTTP/1.0 request, and relays the server's response back to the client.
 * Each connection is handled in its own detached thread, so one slow or idle
 * client (such as a browser's speculative connection) cannot block the rest.
 *
 * The exiting wrappers in csapp.c (Rio_readlineb, Open_clientfd, ...) are not
 * used once the proxy is accepting connections; every error is handled by
 * closing that connection so the proxy keeps running.
 */
#include "csapp.h"

#define DEFAULT_PORT "80"

/* You won't lose style points for including this long line in your code */
static const char *user_agent_hdr = "User-Agent: Mozilla/5.0 (X11; Linux x86_64; rv:10.0.3) Gecko/20120305 Firefox/10.0.3\r\n";
static const char *connection_hdr = "Connection: close\r\n";
static const char *proxy_connection_hdr = "Proxy-Connection: close\r\n";

void *thread(void *vargp);
void handle_client(int clientfd);
int parse_uri(const char *uri, char *hostname, char *port, char *path);
int forward_request(rio_t *client_rio, int serverfd, const char *hostname,
                    const char *port, const char *path);
void forward_response(int serverfd, int clientfd);
int header_is(const char *line, const char *name);
void client_error(int fd, const char *cause, const char *errnum,
                  const char *shortmsg, const char *longmsg);

int main(int argc, char **argv)
{
    int listenfd;
    int *connfdp;
    pthread_t tid;
    struct sockaddr_storage clientaddr;
    socklen_t clientlen;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <port>\n", argv[0]);
        exit(1);
    }

    /* Writing to a socket the peer has closed must not kill the proxy */
    Signal(SIGPIPE, SIG_IGN);

    if ((listenfd = open_listenfd(argv[1])) < 0) {
        fprintf(stderr, "Cannot listen on port %s\n", argv[1]);
        exit(1);
    }

    while (1) {
        clientlen = sizeof(clientaddr);
        if ((connfdp = malloc(sizeof(int))) == NULL)
            continue;
        if ((*connfdp = accept(listenfd, (SA *)&clientaddr, &clientlen)) < 0) {
            free(connfdp);
            continue;
        }
        /* The descriptor is passed in its own block so threads don't race on it */
        if (pthread_create(&tid, NULL, thread, connfdp) != 0) {
            close(*connfdp);
            free(connfdp);
        }
    }
}

/*
 * thread - Serves one client connection, then closes it
 */
void *thread(void *vargp)
{
    int clientfd = *((int *)vargp);

    pthread_detach(pthread_self());
    free(vargp);
    handle_client(clientfd);
    close(clientfd);
    return NULL;
}

/*
 * handle_client - Reads one request from the client, forwards it to the end
 *     server, and relays the response back
 */
void handle_client(int clientfd)
{
    char buf[MAXLINE], method[MAXLINE], uri[MAXLINE], version[MAXLINE];
    char hostname[MAXLINE], port[MAXLINE], path[MAXLINE];
    rio_t client_rio;
    int serverfd;

    /* Read and check the request line */
    rio_readinitb(&client_rio, clientfd);
    if (rio_readlineb(&client_rio, buf, MAXLINE) <= 0)
        return;
    if (sscanf(buf, "%s %s %s", method, uri, version) != 3 ||
        strncmp(version, "HTTP/1.", 7) != 0) {
        client_error(clientfd, buf, "400", "Bad Request",
                     "Proxy could not understand the request line");
        return;
    }
    if (strcasecmp(method, "GET") != 0) {
        client_error(clientfd, method, "501", "Not Implemented",
                     "Proxy does not implement this method");
        return;
    }
    if (parse_uri(uri, hostname, port, path) < 0) {
        client_error(clientfd, uri, "400", "Bad Request",
                     "Proxy only accepts absolute http:// URLs");
        return;
    }

    /* Connect to the end server */
    if ((serverfd = open_clientfd(hostname, port)) < 0) {
        client_error(clientfd, hostname, "502", "Bad Gateway",
                     "Proxy could not connect to the end server");
        return;
    }

    if (forward_request(&client_rio, serverfd, hostname, port, path) == 0)
        forward_response(serverfd, clientfd);
    close(serverfd);
}

/*
 * parse_uri - Splits an absolute URL of the form http://host[:port][/path]
 *     into its hostname, port (80 if none is given) and path (/ if none is
 *     given). Returns 0 on success and -1 if the URL is not of that form.
 */
int parse_uri(const char *uri, char *hostname, char *port, char *path)
{
    const char *host_start, *host_end, *port_start;
    size_t host_len, port_len;

    if (strncasecmp(uri, "http://", 7) != 0)
        return -1;
    host_start = uri + 7;

    /* The host (and optional port) runs until the path, query, or end */
    host_end = host_start + strcspn(host_start, "/?");
    if (*host_end == '/')
        strcpy(path, host_end);
    else
        sprintf(path, "/%s", host_end);  /* "http://host?q" becomes "/?q" */

    port_start = memchr(host_start, ':', host_end - host_start);
    if (port_start == NULL) {
        host_len = host_end - host_start;
        strcpy(port, DEFAULT_PORT);
    } else {
        host_len = port_start - host_start;
        port_len = host_end - (port_start + 1);
        if (port_len == 0) {
            strcpy(port, DEFAULT_PORT);
        } else {
            memcpy(port, port_start + 1, port_len);
            port[port_len] = '\0';
        }
    }
    if (host_len == 0)
        return -1;
    memcpy(hostname, host_start, host_len);
    hostname[host_len] = '\0';
    return 0;
}

/*
 * forward_request - Sends the HTTP/1.0 request line, then copies the client's
 *     request headers to the server. The client's Host header is kept (one is
 *     added if the client sent none), the User-Agent, Connection and
 *     Proxy-Connection headers are replaced with the proxy's own, and every
 *     other header is forwarded unchanged. Returns 0 on success and -1 if
 *     either connection fails or the client disconnects before ending its
 *     headers.
 */
int forward_request(rio_t *client_rio, int serverfd, const char *hostname,
                    const char *port, const char *path)
{
    char buf[MAXLINE];
    ssize_t n;
    int has_host = 0;

    snprintf(buf, MAXLINE, "GET %s HTTP/1.0\r\n", path);
    if (rio_writen(serverfd, buf, strlen(buf)) < 0)
        return -1;

    /* Headers end at an empty line */
    while (1) {
        if ((n = rio_readlineb(client_rio, buf, MAXLINE)) <= 0)
            return -1;
        if (strcmp(buf, "\r\n") == 0 || strcmp(buf, "\n") == 0)
            break;
        if (header_is(buf, "User-Agent") || header_is(buf, "Connection") ||
            header_is(buf, "Proxy-Connection"))
            continue;
        if (header_is(buf, "Host"))
            has_host = 1;
        if (rio_writen(serverfd, buf, n) < 0)
            return -1;
    }

    if (!has_host) {
        if (strcmp(port, DEFAULT_PORT) == 0)
            snprintf(buf, MAXLINE, "Host: %s\r\n", hostname);
        else
            snprintf(buf, MAXLINE, "Host: %s:%s\r\n", hostname, port);
        if (rio_writen(serverfd, buf, strlen(buf)) < 0)
            return -1;
    }
    if (rio_writen(serverfd, (void *)user_agent_hdr, strlen(user_agent_hdr)) < 0 ||
        rio_writen(serverfd, (void *)connection_hdr, strlen(connection_hdr)) < 0 ||
        rio_writen(serverfd, (void *)proxy_connection_hdr,
                   strlen(proxy_connection_hdr)) < 0 ||
        rio_writen(serverfd, "\r\n", 2) < 0)
        return -1;
    return 0;
}

/*
 * forward_response - Copies the server's response to the client byte for
 *     byte until the server closes the connection. read() and rio_writen()
 *     are used rather than line-based functions so binary data such as
 *     images passes through unchanged.
 */
void forward_response(int serverfd, int clientfd)
{
    char buf[MAXBUF];
    ssize_t n;

    while (1) {
        n = read(serverfd, buf, MAXBUF);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)  /* EOF, or an error such as ECONNRESET */
            return;
        if (rio_writen(clientfd, buf, n) < 0)
            return;  /* The client went away */
    }
}

/*
 * header_is - Returns 1 if the header line has the given name, ignoring case
 */
int header_is(const char *line, const char *name)
{
    size_t len = strlen(name);

    return strncasecmp(line, name, len) == 0 && line[len] == ':';
}

/*
 * client_error - Sends an HTTP error response to the client
 */
void client_error(int fd, const char *cause, const char *errnum,
                  const char *shortmsg, const char *longmsg)
{
    char buf[MAXLINE], body[MAXBUF];

    snprintf(body, MAXBUF,
             "<html><title>Proxy Error</title><body>\r\n"
             "%s: %s\r\n<p>%s: %.200s\r\n</body></html>\r\n",
             errnum, shortmsg, longmsg, cause);

    snprintf(buf, MAXLINE, "HTTP/1.0 %s %s\r\n", errnum, shortmsg);
    if (rio_writen(fd, buf, strlen(buf)) < 0)
        return;
    snprintf(buf, MAXLINE, "Content-type: text/html\r\n"
             "Content-length: %zu\r\n\r\n", strlen(body));
    if (rio_writen(fd, buf, strlen(buf)) < 0)
        return;
    rio_writen(fd, body, strlen(body));
}
