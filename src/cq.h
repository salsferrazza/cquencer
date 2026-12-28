#include <netinet/in.h>

// the max number of TCP connections that can wait in the queue
#define CONNECTION_BACKLOG 512

// maximum size of a sequence number netstring
#define MAX_SEQ_NS_LEN 25

// the maximum size of a frame
#define MAX_FRAME_LENGTH 1500

// reset sequence number on SIGHUP?
#define RESET_SEQ_ON_SIGHUP 0

/**

Components of the maximum payload size are:

1) The maximum size of a sequence number netstring, which is 24, i.e.:

                     20:18446744073709551615,

2) The maximum size of the payload netstring formatting, which is 6:
           
                            1468:,
   
3) The maximum size of the frame netstring formatting, which is also 6   

 */

#define MAX_PAYLOAD_LENGTH (MAX_FRAME_LENGTH - 36)

// maximum size of a payload netstring: "1464:" (5) + payload (1464) + "," (1) + '\0' (1)
#define MAX_PAYLOAD_NS_LEN (MAX_PAYLOAD_LENGTH + 7)

// maximum size of per-connection pipelined response buffer
#define MAX_WRITE_BUFFER_LEN MAX_FRAME_LENGTH

enum ConnectionState {
  CONN_STATE_REQ = 0,
  CONN_STATE_RES,
  CONN_STATE_END,
};

typedef unsigned char byte;
typedef struct addrinfo addrinfo;
typedef struct pollfd pollfd;
typedef struct sockaddr sockaddr;
typedef struct sockaddr_in sockaddr_in;
typedef struct sockaddr_storage sockaddr_storage;
typedef struct timespec timespec;
typedef struct Vector Vector;

typedef struct {
  int fd;
  enum ConnectionState state;
  char client_addr[INET6_ADDRSTRLEN];
  int connected_at;
  int client_port;
  char read_buffer[MAX_FRAME_LENGTH];
  char write_buffer[MAX_WRITE_BUFFER_LEN];
} Connection;

static bool parse_listener(const char *arg, char host[INET6_ADDRSTRLEN],
                           const char **port);
static bool accept_new_connection(void);
static bool append_write_buffer(Connection *conn, const char *data);
static bool process_pending_signals(void);
static void handle_tcp_io(Connection *conn);
static void handle_udp_io(void);
static bool send_current_sequence_num(Connection *conn);
static void now(char* datestr);
static int secs(void);
static void logfile_name(char* logname);
static void cleanup(void);
static void register_signals(void);
static void handle_signals(const int sig);
static void handle_sigint(int sig);
static void handle_sigusr1(int sig);
static void handle_sigusr2(int sig);
static void handle_sighup(int sig);
static void usage(void);
static double get_mps(void);

// to store the address information of the server
addrinfo *server_info = NULL;

// set at non-zero for cq to log messages to a local file in same directory
int LOGMSG = 0;
