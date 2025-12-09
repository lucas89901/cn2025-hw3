#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>

#include <openssl/evp.h>
#include <zlib.h>

#include "def.h"

using namespace std;

void setIP(char *dst, char *src) {
    if (strcmp(src, "0.0.0.0") == 0 || strcmp(src, "local") == 0 ||
        strcmp(src, "localhost") == 0) {
        sscanf("127.0.0.1", "%s", dst);
    } else {
        sscanf(src, "%s", dst);
    }
    return;
}

void SendAck(int sock_fd, int ackNumber, int sackNumber, sockaddr *recv_addr) {
    segment sgmt = {};
    sgmt.head.ack = 1;
    sgmt.head.ackNumber = ackNumber;
    sgmt.head.sackNumber = sackNumber;
    printf("send\tack\t#%d,\tsack\t#%d\n", ackNumber, sackNumber);
    sendto(sock_fd, &sgmt, sizeof(sgmt), 0, (struct sockaddr *)recv_addr,
           sizeof(sockaddr));
}

void Flush(int file_fd, segment *buf, EVP_MD_CTX *mdctx) {
    printf("flush\n");
    for (int i = 0; i < MAX_SEG_BUF_SIZE; ++i) {
        if (!buf->head.seqNumber) {
            break;
        }
        if ((write(file_fd, buf[i].data, buf[i].head.length)) < 0) {
            perror("write");
            exit(1);
        }
        EVP_DigestUpdate(mdctx, buf[i].data, buf[i].head.length);
    }

    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hash_size;
    EVP_MD_CTX *mdctx2 = EVP_MD_CTX_new();
    EVP_MD_CTX_copy_ex(mdctx2, mdctx);
    EVP_DigestFinal_ex(mdctx2, hash, &hash_size);
    EVP_MD_CTX_free(mdctx2);
    off_t offset;
    if ((offset = lseek(file_fd, 0, SEEK_CUR)) < 0) {
        perror("lseek");
        exit(1);
    }
    printf("sha256\t%ld\t", offset);
    for (int i = 0; i < hash_size; ++i) {
        cout << hex << setfill('0') << setw(2) << (unsigned int)hash[i];
    }
    cout << endl;
}

// ./receiver <recv_ip> <recv_port> <agent_ip> <agent_port> <dst_filepath>
int main(int argc, char *argv[]) {
    // parse arguments
    if (argc != 6) {
        cerr << "Usage: " << argv[0]
             << " <recv_ip> <recv_port> <agent_ip> <agent_port> <dst_filepath>"
             << endl;
        exit(1);
    }

    int recv_port, agent_port;
    char recv_ip[50], agent_ip[50];
    // read argument
    setIP(recv_ip, argv[1]);
    sscanf(argv[2], "%d", &recv_port);
    setIP(agent_ip, argv[3]);
    sscanf(argv[4], "%d", &agent_port);

    // make socket related stuff
    int sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(recv_port);
    addr.sin_addr.s_addr = inet_addr(recv_ip);
    memset(addr.sin_zero, '\0', sizeof(addr.sin_zero));
    bind(sock_fd, (struct sockaddr *)&addr, sizeof(addr));

    struct sockaddr_in recv_addr;
    recv_addr.sin_family = AF_INET;
    recv_addr.sin_port = htons(agent_port);
    recv_addr.sin_addr.s_addr = inet_addr(agent_ip);
    socklen_t recv_addr_len = sizeof(recv_addr);

    // Ensure buf[0].head.seqNumber == buf_base.
    int buf_base = 1;
    segment *buf = (segment *)malloc(sizeof(buf[0]) * MAX_SEG_BUF_SIZE);
    bzero(buf, sizeof(segment) * MAX_SEG_BUF_SIZE);
    int base = 1;

    int file_fd;
    if ((file_fd = open(argv[5], O_WRONLY | O_CREAT, 0666)) < 0) {
        perror("open");
        return 1;
    }
    EVP_MD_CTX *mdctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(mdctx, EVP_sha256(), NULL);

    while (true) {
        segment recv_sgmt;
        recvfrom(sock_fd, &recv_sgmt, sizeof(recv_sgmt), 0,
                 (struct sockaddr *)&recv_addr, &recv_addr_len);
        if (crc32(0, (const Bytef *)recv_sgmt.data, MAX_SEG_SIZE) !=
            recv_sgmt.head.checksum) {
            printf("drop\tdata\t#%d\t(corrupted)\n", recv_sgmt.head.seqNumber);
            SendAck(sock_fd, base - 1, base - 1, (sockaddr *)&recv_addr);
        } else if (recv_sgmt.head.fin) {
            printf("recv\tfin\n");
            segment finack = {};
            finack.head.ack = 1;
            finack.head.fin = 1;
            finack.head.ackNumber = recv_sgmt.head.seqNumber;
            finack.head.sackNumber = recv_sgmt.head.seqNumber;
            printf("send\tfinack\n");
            sendto(sock_fd, &finack, sizeof(finack), 0,
                   (struct sockaddr *)&recv_addr, recv_addr_len);

            Flush(file_fd, buf, mdctx);

            unsigned char hash[EVP_MAX_MD_SIZE];
            unsigned int hash_size;
            EVP_DigestFinal_ex(mdctx, hash, &hash_size);
            EVP_MD_CTX_free(mdctx);
            printf("finsha\t");
            for (int i = 0; i < hash_size; ++i) {
                cout << hex << setfill('0') << setw(2) << (unsigned int)hash[i];
            }
            cout << endl;
            break;
        } else if (recv_sgmt.head.seqNumber >= buf_base + MAX_SEG_BUF_SIZE) {
            printf("drop\tdata\t#%d\t(buffer overflow)\n",
                   recv_sgmt.head.seqNumber);
            SendAck(sock_fd, base - 1, base - 1, (sockaddr *)&recv_addr);
        } else if (recv_sgmt.head.seqNumber == base) {
            printf("recv\tdata\t#%d\t(in order)\n", recv_sgmt.head.seqNumber);
            memcpy(buf + (recv_sgmt.head.seqNumber - buf_base), &recv_sgmt,
                   sizeof(recv_sgmt));

            while (base < buf_base + MAX_SEG_BUF_SIZE &&
                   buf[base - buf_base].head.seqNumber) {
                ++base;
            }
            SendAck(sock_fd, base - 1, recv_sgmt.head.seqNumber,
                    (sockaddr *)&recv_addr);
            if (base == buf_base + MAX_SEG_BUF_SIZE) {
                Flush(file_fd, buf, mdctx);
                buf_base = base;
                bzero(buf, sizeof(buf[0]) * MAX_SEG_BUF_SIZE);
            }
        } else {
            printf("recv\tdata\t#%d\t(out of order , sack-ed)\n",
                   recv_sgmt.head.seqNumber);
            memcpy(buf + (recv_sgmt.head.seqNumber - buf_base), &recv_sgmt,
                   sizeof(recv_sgmt));
            SendAck(sock_fd, base - 1, recv_sgmt.head.seqNumber,
                    (sockaddr *)&recv_addr);
        }
    }

    close(sock_fd);
    close(file_fd);
    free(buf);
    return 0;
}
