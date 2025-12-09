#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <list>

#include <zlib.h>

#include "def.h"

using namespace std;

struct SenderSegment {
    segment sgmt;
    int sent = 0;
};

enum class State {
    kSlowStart = 0,
    kCongestionAvoidance,
};

void setIP(char *dst, char *src) {
    if (strcmp(src, "0.0.0.0") == 0 || strcmp(src, "local") == 0 ||
        strcmp(src, "localhost") == 0) {
        sscanf("127.0.0.1", "%s", dst);
    } else {
        sscanf(src, "%s", dst);
    }
    return;
}

void Send(int sock_fd, SenderSegment &segment, sockaddr *dest_addr, int cwnd) {
    sendto(sock_fd, &segment.sgmt, sizeof(segment.sgmt), 0, dest_addr,
           sizeof(sockaddr));
    if (!segment.sent) {
        printf("send\tdata\t#%d,\twinSize = %d\n", segment.sgmt.head.seqNumber,
               cwnd);
    } else {
        printf("resnd\tdata\t#%d,\twinSize = %d\n", segment.sgmt.head.seqNumber,
               cwnd);
    }
    ++segment.sent;
}

// Sends segments in [wnd_end, queue.begin() + cwnd).
void SendNew(int sock_fd, list<SenderSegment> &queue, sockaddr *dest_addr,
             int cwnd, list<SenderSegment>::iterator &wnd_end) {
    bool send = false;
    auto it = queue.begin();
    for (int i = 0; i < cwnd && it != queue.end(); ++i, ++it) {
        if (it == wnd_end) {
            send = true;
        }
        if (send) {
            Send(sock_fd, *it, dest_addr, cwnd);
        }
    }
    wnd_end = it;
}

// ./sender <send_ip> <send_port> <agent_ip> <agent_port> <src_filepath>
int main(int argc, char *argv[]) {
    // parse arguments
    if (argc != 6) {
        cerr << "Usage: " << argv[0]
             << " <send_ip> <send_port> <agent_ip> <agent_port> <src_filepath>"
             << endl;
        exit(1);
    }

    int send_port, agent_port;
    char send_ip[50], agent_ip[50];
    // read argument
    setIP(send_ip, argv[1]);
    sscanf(argv[2], "%d", &send_port);
    setIP(agent_ip, argv[3]);
    sscanf(argv[4], "%d", &agent_port);

    // make socket related stuff
    int sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(send_port);
    addr.sin_addr.s_addr = inet_addr(send_ip);
    memset(addr.sin_zero, '\0', sizeof(addr.sin_zero));
    bind(sock_fd, (struct sockaddr *)&addr, sizeof(addr));

    struct sockaddr_in recv_addr;
    recv_addr.sin_family = AF_INET;
    recv_addr.sin_port = htons(agent_port);
    recv_addr.sin_addr.s_addr = inet_addr(agent_ip);
    socklen_t recv_addr_len = sizeof(recv_addr);

    // Split file into segments.
    int file_fd;
    if ((file_fd = open(argv[5], O_RDONLY)) < 0) {
        perror("open");
        exit(1);
    }
    list<SenderSegment> queue;
    segment sgmt = {};
    int seqNumber = 1;
    int data_length = 0;
    while ((data_length = read(file_fd, sgmt.data, MAX_SEG_SIZE)) > 0) {
        sgmt.head.seqNumber = seqNumber++;
        sgmt.head.length = data_length;
        sgmt.head.checksum = crc32(0L, (const Bytef *)sgmt.data, MAX_SEG_SIZE);
        queue.push_back({.sgmt = sgmt});
    }
    close(file_fd);
    cerr << "queue.size() = " << queue.size() << endl;

    State state = State::kSlowStart;
    double cwnd = 1;
    list<SenderSegment>::iterator wnd_end = ++queue.begin();
    int threshold = 16;
    int dup_ack = 0;
    timeval timer;
    Send(sock_fd, queue.front(), (sockaddr *)&recv_addr, cwnd);
    if (gettimeofday(&timer, NULL) < 0) {
        perror("gettimeofday");
        exit(1);
    }

    pollfd pollfds[1];
    pollfds[0].events = POLLIN;
    pollfds[0].fd = sock_fd;
    while (!queue.empty()) {
        timeval now;
        if (gettimeofday(&now, NULL) < 0) {
            perror("gettimeofday");
            exit(1);
        }
        int elasped = (now.tv_sec - timer.tv_sec) * 1000 +
                      (now.tv_usec - now.tv_usec) / 1000;
        int ready = 0;
        if (elasped < TIMEOUT_MILLISECONDS) {
            if ((ready = poll(pollfds, 1, TIMEOUT_MILLISECONDS - elasped)) <
                0) {
                perror("poll");
                exit(1);
            }
        }
        if (elasped >= TIMEOUT_MILLISECONDS || ready == 0) {
            printf("time\tout,\tthreshold = %d,\twinSize = %d\n", threshold,
                   int(cwnd));
            threshold = max(1, static_cast<int>(cwnd / 2));
            cwnd = 1;
            wnd_end = ++queue.begin();
            dup_ack = 0;

            state = State::kSlowStart;
            Send(sock_fd, queue.front(), (sockaddr *)&recv_addr, cwnd);
            if (gettimeofday(&timer, NULL) < 0) {
                perror("gettimeofday");
                exit(1);
            }
        }

        recvfrom(sock_fd, &sgmt, sizeof(sgmt), 0, (struct sockaddr *)&recv_addr,
                 &recv_addr_len);
        printf("recv\tack\t#%d,\tsack\t#%d\n", sgmt.head.ackNumber,
               sgmt.head.sackNumber);
        if (sgmt.head.ackNumber < queue.front().sgmt.head.seqNumber) {
            ++dup_ack;

            auto sacked =
                find_if(queue.begin(), wnd_end, [&](const SenderSegment &x) {
                    return x.sgmt.head.seqNumber == sgmt.head.sackNumber;
                });
            if (sacked != queue.end()) {
                queue.erase(sacked);
            }

            SendNew(sock_fd, queue, (sockaddr *)&recv_addr, cwnd, wnd_end);
            if (dup_ack == 3) {
                Send(sock_fd, queue.front(), (sockaddr *)&recv_addr, cwnd);
            }
        } else {
            dup_ack = 0;

            auto sacked =
                find_if(queue.begin(), wnd_end, [&](const SenderSegment &x) {
                    return x.sgmt.head.seqNumber == sgmt.head.sackNumber;
                });
            if (sacked != queue.end()) {
                queue.erase(sacked);
            }
            while (!queue.empty() &&
                   queue.front().sgmt.head.seqNumber <= sgmt.head.ackNumber) {
                queue.pop_front();
            }

            if (state == State::kSlowStart) {
                if (++cwnd >= threshold) {
                    state = State::kCongestionAvoidance;
                }
            } else {
                cwnd += 1.0 / cwnd;
            }

            SendNew(sock_fd, queue, (sockaddr *)&recv_addr, cwnd, wnd_end);
            if (gettimeofday(&timer, NULL) < 0) {
                perror("gettimeofday");
                exit(1);
            }
        }
    }

    segment fin = {};
    fin.head.seqNumber = seqNumber;
    fin.head.fin = 1;
    fin.head.checksum = crc32(0L, (const Bytef *)sgmt.data, MAX_SEG_SIZE);
    sendto(sock_fd, &fin, sizeof(fin), 0, (struct sockaddr *)&recv_addr,
           sizeof(sockaddr));
    printf("send\tfin\n");
    recvfrom(sock_fd, &sgmt, sizeof(sgmt), 0, (struct sockaddr *)&recv_addr,
             &recv_addr_len);
    printf("recv\tfinack\n");
    return 0;
}
