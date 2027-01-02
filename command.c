/*
Authors:
    Guenter Geiger <geiger@epy.co.at>
    Roman Haefeli <reduzent@gmail.com>
*/

/* this doesn't run on Windows (yet?) */
#ifndef _WIN32

#include <m_pd.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CLASSNAME "command"
#define LIBVERSION "0.6"
#define INBUFSIZE 65536
#define FREE_KILL_TIMEOUT_MS 500
#define LINEBUF_INITSIZE 4096
#define LINEBUF_MAXSIZE 65536

void sys_rmpollfn(int fd);
void sys_addpollfn(int fd, void* fn, void *ptr);

static t_class *command_class;

static void drop_priority(void)
{
#if (_POSIX_PRIORITY_SCHEDULING - 0) >=  200112L
    struct sched_param par;
    par.sched_priority = 0;
    sched_setscheduler(0,SCHED_OTHER,&par);
#endif
}

static const char* command_atom2string(const t_atom*ap, char*buffer, unsigned int buffersize) {
    if (ap->a_type == A_SYMBOL) {
        /* use the raw symbol name: atom_string() backslash-escapes spaces,
           dollars etc., which must not leak into argv or the child's stdin */
        strncpy(buffer, ap->a_w.w_symbol->s_name, buffersize - 1);
        buffer[buffersize - 1] = '\0';
    } else {
        atom_string(ap, buffer, buffersize);
    }
    return buffer;
}

typedef struct _linebuf
{
    char *buf;
    int size;
    int len;
} t_linebuf;

typedef struct _command
{
    t_object x_obj;
    int fd_stdout_pipe[2];
    int fd_stdin_pipe[2];
    int fd_stderr_pipe[2];
    int pid;
    int x_del;
    int x_bin;  // -b flag: binary output
    int x_sync; // -s flag: synchronous (blocking) mode of operation
    t_outlet* x_done;
    t_outlet* x_stdout;
    t_outlet* x_stderr;
    t_clock* x_clock;
    t_symbol *path;
    t_linebuf x_lb_out;
    t_linebuf x_lb_err;
} t_command;

void command_cleanup(t_command* x)
{
    if (x->fd_stdout_pipe[0] >= 0) sys_rmpollfn(x->fd_stdout_pipe[0]);
    if (x->fd_stderr_pipe[0] >= 0) sys_rmpollfn(x->fd_stderr_pipe[0]);

    if (x->fd_stdout_pipe[0] >= 0) close(x->fd_stdout_pipe[0]);
    if (x->fd_stdout_pipe[1] >= 0) close(x->fd_stdout_pipe[1]);
    if (x->fd_stdin_pipe[0]  >= 0) close(x->fd_stdin_pipe[0]);
    if (x->fd_stdin_pipe[1]  >= 0) close(x->fd_stdin_pipe[1]);
    if (x->fd_stderr_pipe[0] >= 0) close(x->fd_stderr_pipe[0]);
    if (x->fd_stderr_pipe[1] >= 0) close(x->fd_stderr_pipe[1]);

    x->fd_stdout_pipe[0] = -1;
    x->fd_stdout_pipe[1] = -1;
    x->fd_stdin_pipe[0] = -1;
    x->fd_stdin_pipe[1] = -1;
    x->fd_stderr_pipe[0] = -1;
    x->fd_stderr_pipe[1] = -1;

    x->pid = -1;
    clock_unset(x->x_clock);

    x->x_lb_out.len = 0;
    x->x_lb_err.len = 0;
}

static void command_closefd(t_command *x, int fd)
{
    if (fd == x->fd_stdout_pipe[0])
        x->fd_stdout_pipe[0] = -1;
    else if (fd == x->fd_stderr_pipe[0])
        x->fd_stderr_pipe[0] = -1;
    else
        return;
    /* now we're sure it's our own fd */
    sys_rmpollfn(fd);
    close(fd);
}

// snippet from pd's x_misc.c:fudiparse_binbufout
static void command_doit(void *z, t_binbuf *b, t_outlet *outlet)
{
    t_command *x = (t_command *)z;
    int msg, natom = binbuf_getnatom(b);
    t_atom *at = binbuf_getvec(b);

    for (msg = 0; msg < natom;)
    {
        int emsg;
        for (emsg = msg; emsg < natom && at[emsg].a_type != A_COMMA
            && at[emsg].a_type != A_SEMI; emsg++);

        if (emsg > msg)
        {
            int i;
            for (i = msg; i < emsg; i++)
	    	if (at[i].a_type == A_DOLLAR || at[i].a_type == A_DOLLSYM)
            {
                pd_error(x, "[%s]: got dollar sign in message", CLASSNAME);
                goto nodice;
            }
            if (at[msg].a_type == A_FLOAT)
            {
                if (emsg > msg + 1)
                    outlet_list(outlet,  0, emsg-msg, at + msg);
                else outlet_float(outlet,  at[msg].a_w.w_float);
            }
	    else if (at[msg].a_type == A_SYMBOL)
                outlet_anything(outlet,  at[msg].a_w.w_symbol,
                    emsg-msg-1, at + msg + 1);
        }
    nodice:
        msg = emsg + 1;
    }
}

/* helpers for command_read() for buffered text output */
static void linebuf_init(t_linebuf *lb)
{
    lb->size = LINEBUF_INITSIZE;
    lb->len = 0;
    lb->buf = getbytes(lb->size);
}

static void linebuf_free(t_linebuf *lb)
{
    if (lb->buf)
        freebytes(lb->buf, lb->size);
    lb->buf = 0;
    lb->size = 0;
    lb->len = 0;
}

static int linebuf_grow(t_linebuf *lb)
{
    int newsize = lb->size * 2;
    if (newsize > LINEBUF_MAXSIZE) newsize = LINEBUF_MAXSIZE;
    if (newsize == lb->size) return 0;
    lb->buf = resizebytes(lb->buf, lb->size, newsize);
    lb->size = newsize;
    return 1;
}

static void command_emitline(t_command *x, t_linebuf *lb, t_outlet *outlet)
{
    t_binbuf *bbuf;
    int i;
    for (i = 0; i < lb->len; i++)
        if (lb->buf[i] == '\0' || lb->buf[i] == '\r')
            lb->buf[i] = ' ';
    lb->buf[lb->len] = ';';
    bbuf = binbuf_new();
    binbuf_text(bbuf, lb->buf, lb->len + 1);
    command_doit(x, bbuf, outlet);
    binbuf_free(bbuf);
    lb->len = 0;
}

void command_read(t_command *x, int fd)
{
    // text output mode
    if (x->x_bin == 0) {
        char buf[INBUFSIZE];
        t_linebuf *lb;
        t_outlet *outlet;
        int i;
        int ret;

        if (fd == x->fd_stdout_pipe[0]) {
            lb = &x->x_lb_out;
            outlet = x->x_stdout;
        } else if (fd == x->fd_stderr_pipe[0]) {
            lb = &x->x_lb_err;
            outlet = x->x_stderr;
        } else return;

        ret = read(fd, buf, INBUFSIZE - 1);
        if (ret < 0 && errno == EINTR) return;
        if (ret <= 0) {
            if (ret < 0)
                pd_error(x, "[%s]: pipe read error on fd %d", CLASSNAME, fd);
            else if (lb->len > 0)
                command_emitline(x, lb, outlet);
            command_closefd(x, fd);
            return;
        }

        for (i = 0; i < ret; i++) {
            if (lb->len + 1 >= lb->size && !linebuf_grow(lb))
                command_emitline(x, lb, outlet);
            lb->buf[lb->len++] = buf[i];
            if (buf[i] == '\n')
                command_emitline(x, lb, outlet);
        }
    }
    // binary output mode
    else {
        char buf[INBUFSIZE];
        int outc, n;
        outc = read(fd, buf,INBUFSIZE-1);
        if (outc < 0 && errno == EINTR) return;
        if (outc <= 0) {
            if (outc < 0)
                pd_error(x, "[%s]: pipe read error on fd %d", CLASSNAME, fd);
            command_closefd(x, fd);
            return;
        }
        t_atom *outv = (t_atom *)getbytes(outc * sizeof(t_atom));
        for (n = 0; n < outc; n++)
            SETFLOAT(outv + n, (unsigned char)buf[n]);
        if (fd == x->fd_stdout_pipe[0])
            outlet_list(x->x_stdout, &s_list, outc, outv);
        if (fd == x->fd_stderr_pipe[0])
            outlet_list(x->x_stderr, &s_list, outc, outv);
        freebytes(outv, outc * sizeof(t_atom));
    }
}

static void command_drainfd(t_command *x, int *fd)
{
    while (*fd != -1
      && poll(&(struct pollfd){ .fd = *fd, .events = POLLIN }, 1, 0) == 1)
      command_read(x, *fd);
}

void command_check(t_command* x)
{
    int ret;
    int status;
    int retval = -1;
    ret = waitpid(x->pid,&status,WNOHANG);
    if (ret == x->pid) {
        command_drainfd(x, &x->fd_stdout_pipe[0]);
        command_drainfd(x, &x->fd_stderr_pipe[0]);
        if (WIFEXITED(status))
            retval = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            retval = 128 + WTERMSIG(status);
        command_cleanup(x);
        outlet_float(x->x_done, retval);
    }
    else {
        if (x->x_del < 100) x->x_del+=2; /* increment poll times */
        clock_delay(x->x_clock,x->x_del);
    }
}

static void command_send(t_command *x, t_symbol *s,int ac, t_atom *at)
{
    int i;
    char tmp[MAXPDSTRING];
    int size = 0;
    (void)s;    //suppress warning

    if (ac < 1) return; /* nothing to compose */
    if (x->fd_stdin_pipe[1] == -1) return; /* nothing to send to */

    for (i = 0; i < ac; i++) {
        int len;
        /* keep room for a separator and the terminator */
        if (size > MAXPDSTRING - 2) {
            pd_error(x, "[%s]: message too long, dropping tail", CLASSNAME);
            break;
        }
        command_atom2string(at, tmp + size, MAXPDSTRING - size);
        at++;
        len = (int)strlen(tmp + size);
        if (size + len > MAXPDSTRING - 2) {
            pd_error(x, "[%s]: message too long, dropping tail", CLASSNAME);
            break;
        }
        size += len;
        tmp[size++] = ' ';
    }
    if (size == 0) return;  /* first atom alone filled the buffer */
    tmp[--size] = '\0';     /* strip the trailing separator */
    if (write(x->fd_stdin_pipe[1], tmp, size) == -1) {
        if (errno == EAGAIN)
            pd_error(x, "[%s]: command is not reading stdin (pipe full)", CLASSNAME);
        else
            pd_error(x, "[%s]: writing to stdin of command failed", CLASSNAME);
    }
}

static void command_env(t_command *x, t_symbol *var, t_symbol *val)
{
    if(setenv(var->s_name, val->s_name, 1) < 0)
    {
        pd_error(x, "[%s]: setting environment variable failed. errno: %d", CLASSNAME, errno);
    } else {
        logpost(x, 3, "[%s]: setting %s=%s", CLASSNAME, var->s_name, val->s_name);
    }
}

static void command_exec(t_command *x, t_symbol *s, int ac, t_atom *at)
{
    int i;
    char **argv;
    (void)s; // suppress warning

    if (x->pid != -1) {
        pd_error(x, "[%s]: old process still running", CLASSNAME);
        return;
    }
    if (ac < 1) {
        pd_error(x, "[%s]: no command given", CLASSNAME);
        return;
    }

    /* create stdin */
    if (pipe(x->fd_stdin_pipe) == -1) {
        pd_error(x, "[%s]: unable to create stdin pipe", CLASSNAME);
        command_cleanup(x);
        return;
    }
    /* make stdin non-blocking */
    if (fcntl(x->fd_stdin_pipe[1], F_SETFL,
        fcntl(x->fd_stdin_pipe[1], F_GETFL) | O_NONBLOCK) == -1)
        pd_error(x, "[%s]: cannot set stdin pipe non-blocking", CLASSNAME);

    /* create stdout */
    if (pipe(x->fd_stdout_pipe) == -1) {
        pd_error(x, "[%s]: unable to create stdout pipe", CLASSNAME);
        command_cleanup(x);
        return;
    }

    /* create stderr */
    if (pipe(x->fd_stderr_pipe) == -1) {
        pd_error(x, "[%s]: unable to create stderr pipe", CLASSNAME);
        command_cleanup(x);
        return;
    }

    /* build argv in the parent: getbytes()/atom_string() are not safe to
       call in a forked child */
    argv = getbytes((ac + 1) * sizeof(char*));
    for (i = 0; i < ac; i++) {
        argv[i] = getbytes(MAXPDSTRING);
        command_atom2string(at, argv[i], MAXPDSTRING);
        at++;
    }
    argv[ac] = 0;
    sys_addpollfn(x->fd_stdout_pipe[0],command_read,x);
    sys_addpollfn(x->fd_stderr_pipe[0],command_read,x);

    x->pid = fork();

    if (x->pid == -1) {
        pd_error(x, "[%s]: fork failed", CLASSNAME);
        command_cleanup(x);
        for (i = 0; i < ac; i++)
            freebytes(argv[i], MAXPDSTRING);
        freebytes(argv, (ac + 1) * sizeof(char*));
        return;
    }
    if (x->pid == 0) {
        dup2(x->fd_stdin_pipe[0],  STDIN_FILENO);
        dup2(x->fd_stdout_pipe[1], STDOUT_FILENO);
        dup2(x->fd_stderr_pipe[1], STDERR_FILENO);
        close(x->fd_stdin_pipe[0]);
        close(x->fd_stdin_pipe[1]);
        close(x->fd_stdout_pipe[0]);
        close(x->fd_stdout_pipe[1]);
        close(x->fd_stderr_pipe[0]);
        close(x->fd_stderr_pipe[1]);

        /* drop privileges */
        drop_priority();
        /* lose setuid priveliges */
        if (seteuid(getuid()) == -1)
            _exit(126);
        if (chdir(x->path->s_name) == -1)
            _exit(126);

        /* restore disposition for signals that Pd ignores */
        signal(SIGPIPE, SIG_DFL);
        signal(SIGFPE, SIG_DFL);
        signal(SIGALRM, SIG_DFL);
        execvp(argv[0], argv);

        ssize_t ignored = write(STDERR_FILENO, "[" CLASSNAME "]: cannot execute program\n",
            sizeof("[" CLASSNAME "]: cannot execute program\n") - 1);
        (void)ignored;
        _exit(127);
    }

    close(x->fd_stdin_pipe[0]);
    close(x->fd_stdout_pipe[1]);
    close(x->fd_stderr_pipe[1]);
    x->fd_stdin_pipe[0] = -1;
    x->fd_stdout_pipe[1] = -1;
    x->fd_stderr_pipe[1] = -1;

    for (i = 0; i < ac; i++)
        freebytes(argv[i], MAXPDSTRING);
    freebytes(argv, (ac + 1) * sizeof(char*));

    // should we wait for command to return (blocking mode / -s) or
    // should we schedule a check for later (non-blocking mode)?
    if (x->x_sync)
    {
        int status = 0;
        int retval = -1;
        /* wait for the child to exit, but keep draining its output */
        for (;;) {
            struct pollfd pfd[2];
            if (waitpid(x->pid, &status, WNOHANG) == x->pid)
                break;
            pfd[0].fd = x->fd_stdout_pipe[0];
            pfd[0].events = POLLIN;
            pfd[1].fd = x->fd_stderr_pipe[0];
            pfd[1].events = POLLIN;
            if (poll(pfd, 2, 10) > 0) {
                if (pfd[0].revents & POLLIN)
                    command_read(x, pfd[0].fd);
                if (pfd[1].revents & POLLIN)
                    command_read(x, pfd[1].fd);
            }
        }
        /* the child is gone: drain and EOF both pipes */
        command_drainfd(x, &x->fd_stdout_pipe[0]);
        command_drainfd(x, &x->fd_stderr_pipe[0]);
        if (WIFEXITED(status))
            retval = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            retval = 128 + WTERMSIG(status);
        command_cleanup(x);
        outlet_float(x->x_done, retval);
    } else {
        x->x_del = 4;
        clock_delay(x->x_clock,x->x_del);
    }
}

void command_free(t_command* x)
{
    int status;
    int i;
    int reaped;

    if (x->pid != -1) {
        reaped = (waitpid(x->pid, &status, WNOHANG) == x->pid);
        if (!reaped) {
            if (kill(x->pid, SIGINT) == -1)
                pd_error(x, "[%s]: killing command failed", CLASSNAME);
            /* this blocks Pd for the benefit of a clean cleanup */
            for (i = 0; i < FREE_KILL_TIMEOUT_MS / 10; i++) {
                if (waitpid(x->pid, &status, WNOHANG) == x->pid) {
                    reaped = 1;
                    break;
                }
                nanosleep(&(struct timespec){ .tv_nsec = 10 * 1000000 }, NULL);
            }
            if (!reaped) {
                kill(x->pid, SIGKILL);
                while (waitpid(x->pid, &status, 0) == -1 && errno == EINTR)
                    ;
            }
        }
    }
    linebuf_free(&x->x_lb_out);
    linebuf_free(&x->x_lb_err);
    command_cleanup(x);
    clock_free(x->x_clock);
}

static int command_signalnumber(const char *name)
{
    static const struct {
        const char *name;
        int sig;
    } signames[] = {
        { "HUP",  SIGHUP  }, { "INT",  SIGINT  }, { "QUIT", SIGQUIT },
        { "TERM", SIGTERM }, { "KILL", SIGKILL }, { "USR1", SIGUSR1 },
        { "USR2", SIGUSR2 },
    };
    if (!strncasecmp(name, "SIG", 3))
        name += 3;
    for (int i = 0; i < (int)(sizeof(signames) / sizeof(*signames)); i++)
        if (!strcasecmp(name, signames[i].name))
            return signames[i].sig;
    return -1;
}

void command_kill(t_command *x, t_symbol *s, int ac, t_atom *at)
{
    int sig = SIGTERM;
    if (x->pid == -1) return;
    if (ac > 0) {
        if (at[0].a_type == A_FLOAT)
            sig = (int)at[0].a_w.w_float;
        else if (at[0].a_type == A_SYMBOL)
            sig = command_signalnumber(at[0].a_w.w_symbol->s_name);
        else {
            pd_error(x, "[%s]: 'kill' arg must be either a symbol or float", CLASSNAME);
            return;
        }
        if (sig < 0 || sig > 31) {
            pd_error(x, "[%s] unkown signal", CLASSNAME);
            return;
        }
    }
    if (kill(x->pid, sig) == -1)
    {
        pd_error(x, "[%s]: killing command failed", CLASSNAME);
    }
}

static void *command_new(t_symbol *s, int argc, t_atom *argv)
{
    t_command *x = (t_command *)pd_new(command_class);
    (void)s->s_name;

    x->fd_stdout_pipe[0] = -1; // read end
    x->fd_stdout_pipe[1] = -1; // write end
    x->fd_stdin_pipe[0] = -1;  // read end
    x->fd_stdin_pipe[1] = -1;  // write end
    x->fd_stderr_pipe[0] = -1; // read end
    x->fd_stderr_pipe[1] = -1; // write end

    x->pid = -1;

    x->x_done = outlet_new(&x->x_obj, &s_float);
    x->x_stdout = outlet_new(&x->x_obj, 0);
    x->x_stderr = outlet_new(&x->x_obj, 0);
    x->x_clock = clock_new(x, (t_method) command_check);
    x->path = canvas_getdir(canvas_getcurrent());
    linebuf_init(&x->x_lb_out);
    linebuf_init(&x->x_lb_err);

    // check for -b flag (binary output)
    // and for -s flag (synchron mode)
    // snippet from Pd's x_net.c
    x->x_bin = 0;
    x->x_sync = 0;
    for (int i = 0; i < argc; i++) {
        if (argv[i].a_type == A_FLOAT)
            continue;
        if (argv[i].a_type == A_SYMBOL &&
            *argv[i].a_w.w_symbol->s_name == '-') {
            if (!strcmp(argv[i].a_w.w_symbol->s_name, "-b"))
                x->x_bin = 1;
            else if (!strcmp(argv[i].a_w.w_symbol->s_name, "-s"))
                x->x_sync = 1;
            else {
                pd_error(x, "[%s]: unknown flag", CLASSNAME);
                postatom(1, argv + i);
                endpost();
            }
        } else {
            pd_error(x, "[%s]: extra arguments ignored", CLASSNAME);
            postatom(argc - 1, argv + i);
            endpost();
            break;
        }
    }
    return (x);
}

void command_setup(void)
{
    command_class = class_new(gensym("command"), (t_newmethod)command_new,
                        (t_method)command_free,sizeof(t_command), 0, A_GIMME, 0);
    class_addmethod(command_class, (t_method)command_env, gensym("env"),
        A_SYMBOL, A_SYMBOL, 0);
    class_addmethod(command_class, (t_method)command_exec, gensym("exec"),
        A_GIMME, 0);
    class_addmethod(command_class, (t_method)command_kill, gensym("kill"),
        A_GIMME, 0);
    class_addmethod(command_class, (t_method)command_send, gensym("send"),
        A_GIMME, 0);
    logpost(NULL, 2, "[%s]: version %s", CLASSNAME, LIBVERSION);
}

#endif /* _WIN32 */
