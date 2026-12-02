/* Session request parsing around the unmodified TinySSH packet transport. */
#include "vendor/tinyssh/buf.h"
#include "vendor/tinyssh/channel.h"
#include "vendor/tinyssh/packet.h"
#include "vendor/tinyssh/packetparser.h"
#include "vendor/tinyssh/ssh.h"
#include "vendor/tinyssh/str.h"
#include "vendor/tinyssh/global.h"

#define SSH_COMMAND_MAX 4096

int packet_channel_request(struct buf *incoming, struct buf *reply,
                           const char *customcmd)
{
    (void)customcmd;
    long long pos = 0;
    crypto_uint8 type, want_reply;
    crypto_uint32 id, length;
    pos = packetparser_uint8(incoming->buf, incoming->len, pos, &type);
    if (type != SSH_MSG_CHANNEL_REQUEST) global_die(111);
    pos = packetparser_uint32(incoming->buf, incoming->len, pos, &id);
    if (id != channel_getid()) global_die(111);
    pos = packetparser_uint32(incoming->buf, incoming->len, pos, &length);
    const char *request = (char *)incoming->buf + pos;
    pos = packetparser_skip(incoming->buf, incoming->len, pos, length);
    pos = packetparser_uint8(incoming->buf, incoming->len, pos, &want_reply);

    int accepted = 0;
    if (str_equaln(request, length, "pty-req")) {
        crypto_uint32 term_length, a, b, x, y, mode_length;
        pos = packetparser_uint32(incoming->buf, incoming->len, pos,
                                  &term_length);
        const char *term = (char *)incoming->buf + pos;
        pos = packetparser_skip(incoming->buf, incoming->len, pos, term_length);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &a);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &b);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &x);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &y);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos,
                                  &mode_length);
        pos = packetparser_skip(incoming->buf, incoming->len, pos, mode_length);
        packetparser_end(incoming->buf, incoming->len, pos);
        if (term_length > 0 && term_length < 64) {
            char name[64];
            for (crypto_uint32 i = 0; i < term_length; i++)
                name[i] = term[i];
            name[term_length] = 0;
            accepted = channel_openterminal(name, a, b, x, y);
        }
    } else if (str_equaln(request, length, "shell")) {
        packetparser_end(incoming->buf, incoming->len, pos);
        if (channel.flagterminal && channel.pid == 0)
            accepted = channel_exec(0);
    } else if (str_equaln(request, length, "exec")) {
        crypto_uint32 command_length;
        pos = packetparser_uint32(incoming->buf, incoming->len, pos,
                                  &command_length);
        const char *command = (const char *)incoming->buf + pos;
        pos = packetparser_skip(incoming->buf, incoming->len, pos,
                                command_length);
        packetparser_end(incoming->buf, incoming->len, pos);
        if (command_length <= SSH_COMMAND_MAX && channel.pid == 0) {
            char text[SSH_COMMAND_MAX + 1];
            int valid = 1;
            for (crypto_uint32 i = 0; i < command_length; i++) {
                if (!command[i]) valid = 0;
                text[i] = command[i];
            }
            text[command_length] = 0;
            if (valid) accepted = channel_exec(text);
        }
    } else if (str_equaln(request, length, "window-change")) {
        crypto_uint32 a, b, x, y;
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &a);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &b);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &x);
        pos = packetparser_uint32(incoming->buf, incoming->len, pos, &y);
        packetparser_end(incoming->buf, incoming->len, pos);
        if (channel.flagterminal && channel.pid > 0) {
            channel_ptyresize(a, b, x, y);
            accepted = 1;
        }
    }

    if (want_reply) {
        buf_purge(reply);
        buf_putnum8(reply, accepted ? SSH_MSG_CHANNEL_SUCCESS :
                                 SSH_MSG_CHANNEL_FAILURE);
        buf_putnum32(reply, id);
        packet_put(reply);
    }
    buf_purge(incoming);
    buf_purge(reply);
    return 1;
}
