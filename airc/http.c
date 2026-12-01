/*
 * http.c - HTTP client via curl subprocess
 *
 * Plan 9 philosophy: compose with existing tools.
 * Uses curl(1) as a subprocess for HTTPS transport.
 * On Plan 9 proper, replace with dial()/webfs.
 *
 * The request (url, headers, body) goes to curl as a config file
 * on its standard input (curl -K -), never on the command line:
 * argv is visible to every user through ps(1), and a single argument
 * is limited in size (128K on Linux), which a long session exceeds.
 */

#include "airc.h"

/*
 * Append s to b as a double-quoted curl config value.
 */
static void
cfgquote(Buf *b, char *s)
{
	bufaddc(b, '"');
	for(; *s; s++){
		switch(*s){
		case '\\':	bufaddstr(b, "\\\\"); break;
		case '"':	bufaddstr(b, "\\\""); break;
		case '\n':	bufaddstr(b, "\\n"); break;
		case '\r':	bufaddstr(b, "\\r"); break;
		case '\t':	bufaddstr(b, "\\t"); break;
		default:	bufaddc(b, *s); break;
		}
	}
	bufaddc(b, '"');
}

/*
 * Write all of buf to fd; -1 if the reader went away.
 */
static int
writeall(int fd, char *buf, int n)
{
	int w;

	while(n > 0){
		w = write(fd, buf, n);
		if(w < 0){
			if(errno == EINTR)
				continue;
			return -1;
		}
		buf += w;
		n -= w;
	}
	return 0;
}

/*
 * Start curl on the request and return its pid.
 * The response body comes back on *fdp; curl's own
 * error messages go to our standard error.
 */
static pid_t
curlexec(char *url, char **hdrs, int nhdrs, char *body, int streaming, int *fdp)
{
	int in[2], out[2], h, r;
	pid_t pid;
	Buf cfg;
	void (*opipe)(int);

	if(pipe(in) < 0 || pipe(out) < 0)
		fatal("pipe: %s", strerror(errno));

	pid = fork();
	if(pid < 0)
		fatal("fork: %s", strerror(errno));

	if(pid == 0){
		/* child: curl process */
		dup2(in[0], 0);
		dup2(out[1], 1);
		close(in[0]);
		close(in[1]);
		close(out[0]);
		close(out[1]);
		execlp("curl", "curl", "-K", "-", (char*)NULL);
		fprintf(stderr, "airc: exec curl: %s\n", strerror(errno));
		_exit(127);
	}

	/* parent */
	close(in[0]);
	close(out[1]);

	bufinit(&cfg);
	bufaddstr(&cfg, "silent\nshow-error\n");
	if(streaming)
		bufaddstr(&cfg, "no-buffer\n");	/* unbuffered for SSE */
	bufaddstr(&cfg, "request = \"POST\"\nurl = ");
	cfgquote(&cfg, url);
	for(h = 0; h < nhdrs; h++){
		bufaddstr(&cfg, "\nheader = ");
		cfgquote(&cfg, hdrs[h]);
	}
	bufaddstr(&cfg, "\ndata-raw = ");	/* data-raw: no @file */
	cfgquote(&cfg, body);
	bufaddc(&cfg, '\n');

	/* curl reads all of its config before it writes, so this cannot deadlock */
	opipe = signal(SIGPIPE, SIG_IGN);
	r = writeall(in[1], cfg.s, cfg.len);
	signal(SIGPIPE, opipe);
	close(in[1]);

	memset(cfg.s, 0, cfg.cap);	/* holds the API key */
	buffree(&cfg);
	if(r < 0)
		warn("curl: request not sent: %s", strerror(errno));

	*fdp = out[0];
	return pid;
}

/*
 * Report a failed request: curl's status, and the response
 * body if it was not what we expected (an API error message).
 */
static int
httpdone(pid_t pid, Buf *other)
{
	int status;

	while(waitpid(pid, &status, 0) < 0)
		if(errno != EINTR)
			return -1;
	if(other != NULL && other->len > 0){
		fprintf(stderr, "airc: unexpected response:\n%s\n", bufstr(other));
		return -1;
	}
	if(!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

/*
 * POST request, read entire response into buf.
 * Returns 0 on success, -1 on error.
 */
int
httppost(char *url, char **hdrs, int nhdrs, char *body, Buf *resp)
{
	int fd, n;
	pid_t pid;
	char tmp[4096];

	pid = curlexec(url, hdrs, nhdrs, body, 0, &fd);

	bufreset(resp);
	while((n = read(fd, tmp, sizeof tmp)) > 0)
		bufadd(resp, tmp, n);
	close(fd);

	return httpdone(pid, NULL);
}

/*
 * Handle one line of an SSE stream. Returns 1 if it was data.
 */
static int
sseline(Buf *line, void (*cb)(char*, int, void*), void *aux)
{
	char *s;
	int len;

	s = bufstr(line);
	len = line->len;
	if(len > 0 && s[len-1] == '\r')
		s[--len] = '\0';
	if(strncmp(s, "data:", 5) != 0)
		return 0;
	s += 5;
	len -= 5;
	if(*s == ' '){
		s++;
		len--;
	}
	if(strcmp(s, "[DONE]") != 0)
		cb(s, len, aux);
	return 1;
}

/*
 * POST request with streaming (SSE).
 * Reads line-by-line, calling cb for each data line.
 * SSE format: "data: {...}\n"
 * Anything else in a stream with no data at all (an HTTP
 * error body, say) is reported as an error.
 */
int
httpstream(char *url, char **hdrs, int nhdrs, char *body,
	void (*cb)(char*, int, void*), void *aux)
{
	int fd, n, i, ndata;
	pid_t pid;
	char tmp[4096];
	Buf line, other;

	pid = curlexec(url, hdrs, nhdrs, body, 1, &fd);
	bufinit(&line);
	bufinit(&other);
	ndata = 0;

	for(;;){
		n = read(fd, tmp, sizeof tmp);
		if(n < 0 && errno == EINTR)
			continue;
		if(n <= 0)
			break;
		for(i = 0; i < n; i++){
			if(tmp[i] != '\n'){
				bufaddc(&line, tmp[i]);
				continue;
			}
			if(sseline(&line, cb, aux))
				ndata++;
			else if(other.len < 4096 && line.len > 0){
				bufadd(&other, line.s, line.len);
				bufaddc(&other, '\n');
			}
			bufreset(&line);
		}
	}
	/* last line */
	if(line.len > 0){
		if(sseline(&line, cb, aux))
			ndata++;
		else if(other.len < 4096)
			bufadd(&other, line.s, line.len);
	}
	buffree(&line);
	close(fd);

	if(ndata > 0)
		bufreset(&other);	/* event: lines and the like */
	n = httpdone(pid, &other);
	buffree(&other);
	return n;
}
