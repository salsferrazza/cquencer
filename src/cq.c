//
// cq  - a central sequence number server that receives unsequenced
//       messages over TCP and sends sequenced UDP packets to 
//       the specified multicast address

// feature test macro for getaddrinfo() from man pages
#define _POSIX_C_SOURCE 200112L

#include <assert.h>
#include <errno.h>
#include <netdb.h>      // for getaddrinfo()
#include <poll.h>       // for poll()
#include <signal.h>     // for signal()
#include <stdbool.h>    // for true/false, duh
#include <stddef.h>     // for size_t
#include <stdio.h>      // for printf(), perror(), fprintf(), puts()
#include <stdlib.h>     // for EXIT_SUCCESS, EXIT_FAILURE, atexit(), exit()
#include <string.h>     // for memcpy(), strncat(), strlen()
#include <sys/socket.h> // for socket(), bind(), listen(), accept(), recv(), send()
#include <time.h>       // for timespec, clock_gettime()
#include <unistd.h>     // for close()
#include <netinet/in.h>
#include <limits.h>
#include <arpa/inet.h>
#include "./vector.h"
#include "./cq.h"

#define MAX_FDS 65536

// Netstring parser state machine per file descriptor
// Buffer is pre-allocated at startup using values from cq.h
typedef struct {
    int state; // 0=LEN, 1=DATA, 2=COMMA
    size_t expected_len;
    size_t data_bytes_read;
    char buffer[MAX_PAYLOAD_LENGTH + 1];
} netstring_parser_t;

static netstring_parser_t parsers[MAX_FDS];

// startup time in UNIX seconds
int started = 0;

// checkpoint UNIX seconds for metrics
int checkpoint_epoch = 0;

// message log file pointer
FILE *logptr;

// multicast address for send()
sockaddr_in multicast_addr;

// string presentation of current PID
char pidstr[11];

// string timestamp of latest sequenced message
char curstamp[21];

// the tcp socket file descriptor
int tcp_fd = -1;

// the udp file descriptor
int udp_fd = -1;

// the sequence number
unsigned long sequence_num = 0;

// a copy of sequence number state for metrics
unsigned long checkpoint_sequence_num = 0;

// temporary storage of sequence number
// as a string for TCP client response
char sequence_chars[21]; // 20 is maximum size of unsigned long as string

// UDP output buffer
char udp_output_buffer[MAX_FRAME_LENGTH + 1];

// storage necessary for each iteration of sequencing
int total_msg_len, payload_len, seq_len = 0;
char payload_ns[MAX_PAYLOAD_NS_LEN];
char seq_ns[MAX_SEQ_NS_LEN]; // 20 + strlen("20:,") + null terminator

// flags set in async-signal-safe handler and serviced in the event loop
static volatile sig_atomic_t sigusr1_pending = 0;
static volatile sig_atomic_t sigusr2_pending = 0;
static volatile sig_atomic_t sighup_pending = 0;
static volatile sig_atomic_t sigint_pending = 0;

// a vector of Connection structs to store the active connections
Vector *connections;

// a vector of pollfd structs to store the file descriptors that we want to
// poll for events
Vector *poll_fds = NULL;

// A bare port retains the wildcard listener. An explicit address must be
// numeric, and bind() decides whether it is available on this host.
static bool parse_listener(const char *arg, char host[INET6_ADDRSTRLEN],
                           const char **port) {
  const char *separator = strrchr(arg, ':');
  host[0] = '\0';
  *port = arg;
  if (separator) {
    const char *begin = arg;
    const char *end = separator;
    int family = AF_INET;
    if (*begin == '[') {
      if (end - begin < 3 || end[-1] != ']') return false;
      begin++;
      end--;
      family = AF_INET6;
    }
    size_t len = end - begin;
    if (!len || len >= INET6_ADDRSTRLEN) return false;
    memcpy(host, begin, len);
    host[len] = '\0';
    struct in6_addr address;
    if (inet_pton(family, host, &address) != 1) return false;
    *port = separator + 1;
  }

  if (**port == '\0' || strspn(*port, "0123456789") != strlen(*port)) return false;
  return strtoul(*port, NULL, 10) <= 65535;
}

int main(int argc, char *argv[]) {

  if (argc < 4) {
    usage();
    exit(1);
  }
    
  atexit(cleanup);
  register_signals();
   
  setbuf(stdout, NULL); // unbuffer STDOUT

  char listen_host[INET6_ADDRSTRLEN];
  const char *listen_port;
  if (!parse_listener(argv[1], listen_host, &listen_port)) {
    usage();
    return EXIT_FAILURE;
  }
  char *send_group = argv[2]; // e.g. 239.255.255.250 for SSDP
  int send_port = atoi(argv[3]); // 0 if error, which is an invalid port

  if (LOGMSG != 0) {
    // derive logfile name from PID and date, create descriptor for writing
    char logname[strlen(pidstr) + strlen("-") + strlen(curstamp) + strlen(".msg")];
    logfile_name((char *) logname);
    logptr = fopen(logname, "wb");
    if (logptr == NULL) {
      perror("fopen()");
      exit(EXIT_FAILURE);
    }
    setbuf(logptr, NULL); // unbuffer log file
  }
  
  // to store the return value of various function calls for error checking
  int rv;
  
  addrinfo hints = {0};     // make sure the struct is empty
  hints.ai_family = AF_UNSPEC;     // don't care whether it's IPv4 or IPv6
  hints.ai_socktype = SOCK_STREAM; // TCP stream sockets
  hints.ai_flags = listen_host[0] ? AI_NUMERICHOST : AI_PASSIVE;
  rv = getaddrinfo(listen_host[0] ? listen_host : NULL, listen_port, &hints, &server_info);
  if (rv != 0) {
    fprintf(stderr, "getaddrinfo(): %s\n", gai_strerror(rv));
    return EXIT_FAILURE;
  }

  // loop through all the results and bind to the first we can
  addrinfo *p = NULL;
  for (p = server_info; p != NULL; p = p->ai_next) {
    // bind socket to an address and port number
    tcp_fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (tcp_fd == -1) {
      perror("socket()");
      continue;
    }

    // Permit socket re-use upon multiple consecutive restarts
    int yes = 1;
    rv = setsockopt(tcp_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (rv == -1) {
      perror("setsockopt()");
      exit(EXIT_FAILURE);
    }

    // bind the socket to the address and port number
    rv = bind(tcp_fd, p->ai_addr, p->ai_addrlen);
    if (rv == -1) {
      perror("bind()");
      close(tcp_fd);
      tcp_fd = -1;
      continue;
    }

    // binding was successful, so break out of the loop
    break;
  }

  // check if we were able to bind to an address and port number
  if (p == NULL) {
    fprintf(stderr, "failed to bind\n");
    exit(EXIT_FAILURE);
  }

  // free server_info because we don't need it anymore
  freeaddrinfo(server_info);
  server_info = NULL; // to avoid dangling pointer (& double free at cleanup())

  // time to listen for incoming connections
  // BACKLOG is the max number of connections that can wait in the queue
  rv = listen(tcp_fd, CONNECTION_BACKLOG);
  if (rv == -1) {
    perror("listen()");
    return EXIT_FAILURE;
  }
  
  // initialize connections vector
  connections = vector_init(sizeof(Connection), 0);

  // initialize the poll_fds vector
  poll_fds = vector_init(sizeof(pollfd), 0);

  // multicast setup for publishing  
  memset(&multicast_addr, 0, sizeof(multicast_addr));
  multicast_addr.sin_family = AF_INET;
  multicast_addr.sin_addr.s_addr = inet_addr(send_group);
  multicast_addr.sin_port = htons(send_port);

  // fd for outbound UDP
  udp_fd = socket(multicast_addr.sin_family, SOCK_DGRAM, 0);
  if (udp_fd < 0) {
    perror("socket()");
    return 1;
  }

  started = secs();
  checkpoint_epoch = started;
  sprintf(seq_ns, "1:0,");
  
  // the event loop
  while (true) {
    if (process_pending_signals()) {
      break;
    }

    // clear the poll_fds vector
    vector_clear(poll_fds);

    // initialize the pollfd struct for the socket file descriptor
    pollfd socket_pfd = {tcp_fd, POLLIN, 0};
    vector_push(poll_fds, &socket_pfd);

    size_t num_connections = vector_length(connections);
    for (size_t i = 0; i < num_connections;) {
      Connection *conn = vector_get(connections, i);
      if (conn->state == CONN_STATE_END) {
        // Clean up parser state to prevent ghost data on fd reuse
        if (conn->fd >= 0 && conn->fd < MAX_FDS) {
          memset(&parsers[conn->fd], 0, sizeof(netstring_parser_t));
        }

        // if the connection is in the end state, close the connection
        close(conn->fd);

        // replace the current connection with the last connection in the vector
        if (i != num_connections - 1) {
          vector_set(connections, i,
                     vector_get(connections, num_connections - 1));
        }

        // remove the last connection from the vector
        vector_pop(connections);

        // decrement the number of connections
        --num_connections;

        continue;
      }

      // create pollfd struct and push it to the poll_fds vector
      pollfd pfd = {
        .fd = conn->fd,
        .events = (conn->state == CONN_STATE_REQ) ? POLLIN : POLLOUT,
        .revents = 0,
      };
      pfd.events = pfd.events | POLLERR;
      vector_push(poll_fds, &pfd);

      ++i;
    }

    // poll for active fds
    rv = poll(vector_data(poll_fds), vector_length(poll_fds), -1);
    if (process_pending_signals()) {
      break;
    }
    if (rv == -1) {
      // this may happen when a signal interrupts execution,
      // so fast-forward to the next iteration of the loop
      continue;
    }

    // process active connections
    size_t num_poll_fds = vector_length(poll_fds);
    for (size_t i = 1; i < num_poll_fds; ++i) {
      // skipped the first pollfd because it's the socket file descriptor

      pollfd *pfd = vector_get(poll_fds, i);
      if (pfd->revents) {
        Connection *conn = vector_get(connections, i - 1);

        if (conn == NULL) {
          continue;
        }

        // process TCP IO and handle sequenced message framing/sending
        handle_tcp_io(conn);

        // checkpoint at minutely interval
        // to use for message rate calculation
        int current_secs = secs();
        if (current_secs - checkpoint_epoch >= 60) {
          checkpoint_sequence_num = sequence_num;
          checkpoint_epoch = current_secs;
        }
      }
    }
    // try to accept a new connection if the listening fd is active
    if (((pollfd *)vector_get(poll_fds, 0))->revents & POLLIN) {
      accept_new_connection();
    }
  }
  return EXIT_SUCCESS;
}

static void usage(void) {
  static const char *usage[] = {
    "cq: a fixed sequencer for atomic broadcast",
    "",
    "Usage: cq [ip:]<tcp port> <multicast group> <multicast port>",
    "  Specify IPv4:port or [IPv6]:port to bind to one local address.",
    "  Messages submitted over TCP are multicast",
    "  to the specified group and port, using nested",
    "  netstring framing.",
    NULL };
  for (int i = 0; usage[i]; ++i) fprintf(stderr, "%s\n", usage[i]);
}

static bool accept_new_connection(void) {
  // accept
  sockaddr_storage client_addr = {};
  socklen_t addr_size = sizeof client_addr;

  int conn_fd = accept(tcp_fd, (sockaddr *) &client_addr, &addr_size);
  if (conn_fd == -1) {
    perror("accept()");
    return false;
  }

  // reject fds we cannot index in parsers[]
  if (conn_fd < 0 || conn_fd >= MAX_FDS) {
    fprintf(stderr, "accept(): fd %d out of range [0, %d)\n", conn_fd, MAX_FDS);
    close(conn_fd);
    return false;
  }

  // initialize static parser state for the new fd
  memset(&parsers[conn_fd], 0, sizeof(netstring_parser_t));

  // creating the struct Conn
  Connection conn = {
    .fd = conn_fd,
    .state = CONN_STATE_REQ,
    .client_port = 0,
    .connected_at = secs()
  };
  conn.client_addr[0] = '\0';
  conn.write_buffer[0] = '\0'; // ensure clean buffer

  // get the client IP and port into a usable format (IPv4 or IPv6)
  if (client_addr.ss_family == AF_INET) {
    struct sockaddr_in *s4 = (struct sockaddr_in *)&client_addr;
    if (inet_ntop(AF_INET, &s4->sin_addr, conn.client_addr,
                  sizeof(conn.client_addr)) == NULL) {
      snprintf(conn.client_addr, sizeof(conn.client_addr), "unknown");
    }
    conn.client_port = ntohs(s4->sin_port);
  } else if (client_addr.ss_family == AF_INET6) {
    struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&client_addr;
    if (inet_ntop(AF_INET6, &s6->sin6_addr, conn.client_addr,
                  sizeof(conn.client_addr)) == NULL) {
      snprintf(conn.client_addr, sizeof(conn.client_addr), "unknown");
    }
    conn.client_port = ntohs(s6->sin6_port);
  } else {
    snprintf(conn.client_addr, sizeof(conn.client_addr), "unknown");
  }

  // add the connection to the connections vector
  if (!vector_push(connections, &conn)) {
    close(conn_fd);
    return false;
  }

  return true;
}

static void handle_udp_io(void) {
  if (strlen(udp_output_buffer) > 0) {
    int nbytes = sendto(
                        udp_fd,
                        udp_output_buffer,
                        strlen(udp_output_buffer),
                        0,
                        (sockaddr *) &multicast_addr,
                        sizeof(multicast_addr)
                        );
    if (nbytes < 0) {
      perror("sendto");
      fprintf(stderr,
              "Could not send datagram to multicast group. Last sequence # sent was %lu\n",
              sequence_num - 1);
      exit(EXIT_FAILURE);
    }
  }
}

static void handle_tcp_io(Connection *conn) {
  if (conn->state == CONN_STATE_REQ) {
    int bytes_read =
      recv(conn->fd, conn->read_buffer, sizeof(conn->read_buffer), 0);
    if (bytes_read == -1) {
      conn->state = CONN_STATE_END;
      return;
    } else if (bytes_read == 0) {
      conn->state = CONN_STATE_END;
      return;
    }

    if (conn->fd < 0 || conn->fd >= MAX_FDS) {
      conn->state = CONN_STATE_END;
      return;
    }
    netstring_parser_t *p = &parsers[conn->fd];
    
    // Process TCP stream using netstring framing into the pre-allocated buffer
    for (int i = 0; i < bytes_read; i++) {
      char c = conn->read_buffer[i];
      
      if (p->state == 0) { // LENGTH
        if (c >= '0' && c <= '9') {
          size_t digit = (size_t)(c - '0');
          if (p->expected_len > (MAX_PAYLOAD_LENGTH - digit) / 10) {
            conn->state = CONN_STATE_END;
            return;
          }
          p->expected_len = p->expected_len * 10 + digit;
        } else if (c == ':') {
          // Safeguard to prevent overflowing the static buffer
          if (p->expected_len > MAX_PAYLOAD_LENGTH) {
            conn->state = CONN_STATE_END;
            return;
          }
          p->state = (p->expected_len == 0) ? 2 : 1; 
        } else if (c == '\n' || c == '\r' || c == ' ') {
          // Allow loose whitespace fallback for manual telnet users
          if (c == '\n' && !send_current_sequence_num(conn)) {
            conn->state = CONN_STATE_END;
            return;
          }
        } else {
          // Framing error on unexpected character
          conn->state = CONN_STATE_END;
          return;
        }
      } else if (p->state == 1) { // DATA
        p->buffer[p->data_bytes_read++] = c;
        if (p->data_bytes_read == p->expected_len) {
          p->buffer[p->expected_len] = '\0';
          p->state = 2;
        }
      } else if (p->state == 2) { // COMMA
        if (c == ',') {
          // FRAME FULLY COMPLETED
          if (p->expected_len == 0) {
            // Heartbeat/query detected (0 length payload: "0:,")
            if (!send_current_sequence_num(conn)) {
              conn->state = CONN_STATE_END;
              return;
            }
          } else {
            // Ensure response buffer can hold the worst-case seq_ns before
            // mutating sequence_num or publishing to multicast
            if (sizeof(conn->write_buffer) - strlen(conn->write_buffer) < MAX_SEQ_NS_LEN) {
              conn->state = CONN_STATE_END;
              return;
            }

            // Format payload netstring verbatim without risking truncation
            payload_len = (int)p->expected_len;
            int prefix_len = snprintf(payload_ns, sizeof(payload_ns), "%d:", payload_len);
            if (prefix_len < 0 ||
                (size_t)prefix_len + p->expected_len + 2 > sizeof(payload_ns)) {
              conn->state = CONN_STATE_END;
              return;
            }
            memcpy(payload_ns + prefix_len, p->buffer, p->expected_len);
            payload_ns[prefix_len + p->expected_len] = ',';
            payload_ns[prefix_len + p->expected_len + 1] = '\0';

            // Standard sequenced message payload
            snprintf(sequence_chars, sizeof(sequence_chars), "%lu", ++sequence_num);
            seq_len = strlen(sequence_chars);
            snprintf(seq_ns, sizeof(seq_ns), "%d:%s,", seq_len, sequence_chars);

            total_msg_len = strlen(seq_ns) + strlen(payload_ns);
            int frame_len = snprintf(udp_output_buffer, sizeof(udp_output_buffer),
                                     "%d:%s%s,", total_msg_len, seq_ns, payload_ns);
            if (frame_len < 0 || (size_t)frame_len >= sizeof(udp_output_buffer)) {
              conn->state = CONN_STATE_END;
              return;
            }

            if (LOGMSG) {
              fprintf(logptr, "%s", udp_output_buffer);
            }
            handle_udp_io();
            memset(udp_output_buffer, 0, MAX_FRAME_LENGTH);

            // populate TCP write buffer for client response
            if (!append_write_buffer(conn, seq_ns)) {
              conn->state = CONN_STATE_END;
              return;
            }
          }

          // Reset parser state for next frame in the stream
          // We do not need to clear the buffer itself, just the state trackers
          p->state = 0;
          p->expected_len = 0;
          p->data_bytes_read = 0;
        } else {
          // Missing comma trailing delimiter
          conn->state = CONN_STATE_END;
          return;
        }
      }
    }
   
  } else if (conn->state == CONN_STATE_RES) {
    size_t to_send = strlen(conn->write_buffer);
    int bytes_sent = send(conn->fd, conn->write_buffer, to_send, 0);
    if (bytes_sent <= 0) {
      conn->state = CONN_STATE_END;
      return;
    }
    if ((size_t)bytes_sent < to_send) {
      memmove(conn->write_buffer, conn->write_buffer + bytes_sent,
              to_send - (size_t)bytes_sent + 1);
      return;
    }
    // Clear write buffer for the next request
    conn->write_buffer[0] = '\0';
    conn->state = CONN_STATE_REQ;
  } else {
    fputs("handle_tcp_io(): invalid state\n", stderr);
    exit(EXIT_FAILURE);
  }
}

static void logfile_name(char *logname) {
  int pid = getpid();
  sprintf((char *) pidstr, "%d", pid);
  now((char *) curstamp);
  sprintf(logname, "%s-%s.msg", pidstr, curstamp);
}

static int secs(void) {
  timespec tv;
  if (clock_gettime(CLOCK_REALTIME, &tv)) perror("error clock_gettime\n");
  return tv.tv_sec;  
}

static void now(char *datestr) {
  timespec tv;
  if (clock_gettime(CLOCK_REALTIME, &tv)) perror("error clock_gettime\n");
  int sec = tv.tv_sec;
  int nsec = tv.tv_nsec;
  sprintf(datestr, "%d%09d", sec, nsec);
}

static double get_mps(void) {
    return ((sequence_num - checkpoint_sequence_num) / (double) (secs() - checkpoint_epoch));      
}

static bool append_write_buffer(Connection *conn, const char *data) {
  size_t cur = strlen(conn->write_buffer);
  size_t add = strlen(data);
  if (add >= sizeof(conn->write_buffer) - cur) {
    return false;
  }
  memcpy(conn->write_buffer + cur, data, add + 1);
  conn->state = CONN_STATE_RES;
  return true;
}

static bool send_current_sequence_num(Connection *conn) {
  return append_write_buffer(conn, seq_ns);
}

static void handle_signals(const int sig) {
  switch(sig) {
  case SIGUSR1:
    sigusr1_pending = 1;
    break;
  case SIGUSR2:
    sigusr2_pending = 1;
    break;
  case SIGINT:
    sigint_pending = 1;
    break;
  case SIGHUP:
    if (RESET_SEQ_ON_SIGHUP) {
      sighup_pending = 1;
    }
    break;
  default:
    return;
  }
}

static bool process_pending_signals(void) {
  if (sigint_pending) {
    sigint_pending = 0;
    handle_sigint(SIGINT);
    return true;
  }
  if (sigusr1_pending) {
    sigusr1_pending = 0;
    handle_sigusr1(SIGUSR1);
  }
  if (sigusr2_pending) {
    sigusr2_pending = 0;
    handle_sigusr2(SIGUSR2);
  }
  if (sighup_pending) {
    sighup_pending = 0;
    handle_sighup(SIGHUP);
  }
  return false;
}

static void register_signals(void) {
  struct sigaction sigact;
  sigact.sa_handler = handle_signals;
  sigemptyset(&sigact.sa_mask);
  sigact.sa_flags = 0;
  sigaction(SIGHUP, &sigact, NULL);
  sigaction(SIGUSR1, &sigact, NULL);
  sigaction(SIGUSR2, &sigact, NULL);
  sigaction(SIGINT, &sigact, NULL);
}

static void cleanup(void) {
  // close the socket file descriptor
  if (tcp_fd != -1) {
    close(tcp_fd);
  }

  if (LOGMSG != 0) {
    // close the message log file descriptor
    if (logptr != NULL) {
      fclose(logptr);
    }
  }

  // free the addrinfo linked list
  if (server_info != NULL) {
    freeaddrinfo(server_info);
  }

  // free the connections vector
  if (connections != NULL) {
    vector_free(connections);
  }

  // free the poll_fds vector
  if (poll_fds != NULL) {
    vector_free(poll_fds);
  }
}

static void handle_sigusr2(int sig) {
  (void)sig;
  for (size_t i = 0; i < vector_length(connections); i++) {
    Connection *conn = vector_get(connections, i);
    fprintf(stderr, "%s:%d %d\n",
            conn->client_addr,
            conn->client_port,
            conn->connected_at);
  }
}

static void handle_sighup(int sig) {
  (void)sig;
  // Reset sequence number without restarting the proces. Don't do it.
  fprintf(stderr, "!!! sequence number reset request from %lu to 0 !!!", sequence_num);
  sequence_num = 0;
  snprintf(sequence_chars, sizeof(sequence_chars), "%lu", sequence_num);
  snprintf(seq_ns, sizeof(seq_ns), "1:0,");
}

static void handle_sigusr1(int sig) {
  (void)sig;
  fprintf(stderr, "mps: %.2f, seq: %lu, tcp: %lu\n", get_mps(), sequence_num, vector_length(connections));
}

static void handle_sigint(int sig) {
  (void)sig;
  // called synchronously from the event loop; main() returns and runs atexit(cleanup)
}
