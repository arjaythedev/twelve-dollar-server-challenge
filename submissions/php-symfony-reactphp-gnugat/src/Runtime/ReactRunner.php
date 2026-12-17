<?php

declare(strict_types=1);

namespace App\Runtime;

use React\EventLoop\Loop;
use React\Socket\Connection;
use React\Socket\ConnectionInterface;
use React\Socket\SocketServer;
use Symfony\Component\HttpFoundation\Request;
use Symfony\Component\HttpFoundation\Response;
use Symfony\Component\HttpKernel\HttpKernelInterface;
use Symfony\Component\HttpKernel\TerminableInterface;
use Symfony\Component\Runtime\RunnerInterface;

/**
 * An HTTP/1.1 server on ReactPHP's sockets: each connection's data is buffered until a request's headers and body
 * have arrived, the request is turned into a Symfony Request and handled by the kernel, and the Response is written
 * back as one string. Connections are kept alive (HTTP/1.1, unless the client sends "Connection: close"), and
 * requests arriving back to back on one connection are handled in order.
 *
 * As symfony/runtime's FrankenPhpWorkerRunner does, the kernel is terminated after each response. Garbage cycles are
 * collected only once memory use passes 1 GiB (see run()).
 */
final class ReactRunner implements RunnerInterface
{
    private const int MAX_HEADER_BYTES = 8 * 1024;

    private const int MAX_BODY_BYTES = 64 * 1024;

    private const int COLLECT_CYCLES_ABOVE_BYTES = 1024 * 1024 * 1024;

    private const int COLLECT_CYCLES_AGAIN_AFTER_BYTES = 256 * 1024 * 1024;

    /** The memory use, in bytes, at which cycles are next collected */
    private int $collectCyclesAbove = self::COLLECT_CYCLES_ABOVE_BYTES;

    public function __construct(
        private readonly HttpKernelInterface $application,
        private readonly string $address,
    ) {
    }

    public function run(): int
    {
        // PHP's cycle collector walks through every object that might be in a cycle, and ReactPHP keeps several alive
        // per open connection: at 35,000 users, each run took 27 ms and freed about 30 objects. Cycles are only
        // collected once memory use passes COLLECT_CYCLES_ABOVE_BYTES, after a response, then again once it grows by
        // COLLECT_CYCLES_AGAIN_AFTER_BYTES, so memory that stays in use doesn't make it collect after every response.
        gc_disable();

        // Up to 4,096 new connections wait to be accepted while the server is busy (the kernel's somaxconn)
        $server = new SocketServer(
            $this->address,
            [
                'tcp' => [
                    'backlog' => 4096,
                ],
            ],
        );
        $server->on('connection', $this->serve(...));
        Loop::run();

        return 0;
    }

    private function serve(ConnectionInterface $connection): void
    {
        $remoteAddress = (string) parse_url((string) $connection->getRemoteAddress(), \PHP_URL_HOST);
        $buffer = '';
        $write = $this->writer($connection);
        $connection->on('data', function (string $data) use ($connection, $remoteAddress, &$buffer, $write): void {
            $buffer .= $data;
            try {
                while (($request = $this->parse($buffer, $remoteAddress)) instanceof Request) {
                    if (!$this->respond($connection, $request, $write)) {
                        $buffer = '';

                        return;
                    }
                }
            } catch (BadRequest $badRequest) {
                $buffer = '';
                $connection->end(
                    'HTTP/1.1 '.$badRequest->status.' '.Response::$statusTexts[$badRequest->status]."\r\n"
                    ."Content-Length: 0\r\nConnection: close\r\n\r\n",
                );
            }
        });
        // A connection reset by the client is reported as an error, then the connection is closed: nothing to do.
        // Without a listener, the error would be thrown out of the event loop and stop the server.
        $connection->on('error', static function (): void {
        });
    }

    /**
     * Writes straight to the connection's socket, which takes a whole response in one fwrite() unless the client's
     * receive window is full. ReactPHP's own write() buffers the data, has the event loop watch the socket until it
     * is writable, writes on the loop's next pass and stops watching: one watcher and one pass per response.
     * When the socket takes only part of a response, the rest goes to ReactPHP's buffer, and so does everything
     * after it on that connection, so responses stay in order.
     * The socket is Connection's $stream, public but marked internal by react/socket.
     *
     * @return \Closure(string): void
     */
    private function writer(ConnectionInterface $connection): \Closure
    {
        if (!$connection instanceof Connection || !\is_resource($connection->stream)) {
            return static function (string $data) use ($connection): void {
                $connection->write($data);
            };
        }
        $stream = $connection->stream;
        $buffered = false;

        return static function (string $data) use ($connection, $stream, &$buffered): void {
            if (!$buffered) {
                $written = @fwrite($stream, $data);
                if (\strlen($data) === $written) {
                    return;
                }
                $data = substr($data, (int) $written);
                $buffered = true;
            }
            $connection->write($data);
        };
    }

    /**
     * Takes the first complete request out of the buffer, or returns null while its headers or body are still
     * arriving.
     *
     * @throws BadRequest
     */
    private function parse(string &$buffer, string $remoteAddress): ?Request
    {
        $headerEnd = strpos($buffer, "\r\n\r\n");
        if (false === $headerEnd) {
            if (\strlen($buffer) > self::MAX_HEADER_BYTES) {
                throw new BadRequest(Response::HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE);
            }

            return null;
        }
        if ($headerEnd > self::MAX_HEADER_BYTES) {
            throw new BadRequest(Response::HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE);
        }

        $lines = explode("\r\n", substr($buffer, 0, $headerEnd));
        $requestLine = explode(' ', array_shift($lines));
        if (3 !== \count($requestLine) || ('HTTP/1.1' !== $requestLine[2] && 'HTTP/1.0' !== $requestLine[2])) {
            throw new BadRequest(Response::HTTP_BAD_REQUEST);
        }
        [$method, $target, $protocol] = $requestLine;
        $server = [
            'REQUEST_METHOD' => $method,
            'REQUEST_URI' => $target,
            'SERVER_PROTOCOL' => $protocol,
            'REMOTE_ADDR' => $remoteAddress,
            'REQUEST_TIME_FLOAT' => microtime(true),
            'REQUEST_TIME' => time(),
        ];
        // Headers as PHP's SAPIs pass them: HTTP_* keys, CONTENT_TYPE and CONTENT_LENGTH without the prefix,
        // repeated headers joined with a comma
        foreach ($lines as $line) {
            $colon = strpos($line, ':');
            if (false === $colon || 0 === $colon) {
                throw new BadRequest(Response::HTTP_BAD_REQUEST);
            }
            $key = strtoupper(str_replace('-', '_', substr($line, 0, $colon)));
            if ('CONTENT_TYPE' !== $key && 'CONTENT_LENGTH' !== $key) {
                $key = 'HTTP_'.$key;
            }
            $value = trim(substr($line, $colon + 1));
            $server[$key] = isset($server[$key]) ? $server[$key].', '.$value : $value;
        }

        if (isset($server['HTTP_TRANSFER_ENCODING'])) {
            throw new BadRequest(Response::HTTP_NOT_IMPLEMENTED);
        }
        $contentLength = $server['CONTENT_LENGTH'] ?? '0';
        if (!ctype_digit($contentLength)) {
            throw new BadRequest(Response::HTTP_BAD_REQUEST);
        }
        $contentLength = (int) $contentLength;
        if ($contentLength > self::MAX_BODY_BYTES) {
            throw new BadRequest(Response::HTTP_REQUEST_ENTITY_TOO_LARGE);
        }
        $bodyStart = $headerEnd + 4;
        if (\strlen($buffer) < $bodyStart + $contentLength) {
            return null;
        }
        $body = substr($buffer, $bodyStart, $contentLength);
        $buffer = substr($buffer, $bodyStart + $contentLength);

        $query = [];
        $queryStart = strpos($target, '?');
        if (false !== $queryStart) {
            $server['QUERY_STRING'] = substr($target, $queryStart + 1);
            parse_str($server['QUERY_STRING'], $query);
        }

        return new Request(
            $query,
            [],
            [],
            [],
            [],
            $server,
            $body,
        );
    }

    /**
     * Has the kernel handle the request and writes the response: returns false when the connection is then closed.
     *
     * @param \Closure(string): void $write
     */
    private function respond(ConnectionInterface $connection, Request $request, \Closure $write): bool
    {
        $response = $this->application->handle($request);

        $connectionHeader = strtolower($request->headers->get('Connection') ?? '');
        $keepAlive = 'HTTP/1.1' === $request->server->get('SERVER_PROTOCOL')
            ? 'close' !== $connectionHeader
            : 'keep-alive' === $connectionHeader;

        $status = $response->getStatusCode();
        $content = (string) $response->getContent();
        // A response to a HEAD request has no content, and keeps the Content-Length its GET response would have
        $head = $request->isMethod('HEAD');
        $message = 'HTTP/1.1 '.$status.' '.(Response::$statusTexts[$status] ?? '')."\r\n";
        // Set-Cookie included; Content-Length is set from the content below
        foreach ($response->headers->all() as $name => $values) {
            if ('content-length' === $name && !$head) {
                continue;
            }
            foreach ($values as $value) {
                $message .= $name.': '.$value."\r\n";
            }
        }
        if (!$head) {
            $message .= 'content-length: '.\strlen($content)."\r\n";
        }
        if (!$keepAlive) {
            $message .= "connection: close\r\n";
        }
        // ResponseListener has already emptied the content of a response to a HEAD request
        $write($message."\r\n".$content);
        if (!$keepAlive) {
            $connection->end();
        }

        if ($this->application instanceof TerminableInterface) {
            $this->application->terminate(
                $request,
                $response,
            );
        }

        if (memory_get_usage() >= $this->collectCyclesAbove) {
            gc_collect_cycles();
            $this->collectCyclesAbove = max(
                self::COLLECT_CYCLES_ABOVE_BYTES,
                memory_get_usage() + self::COLLECT_CYCLES_AGAIN_AFTER_BYTES,
            );
        }

        return $keepAlive;
    }
}
