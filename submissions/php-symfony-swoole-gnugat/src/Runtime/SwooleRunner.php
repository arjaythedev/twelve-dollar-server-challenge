<?php

declare(strict_types=1);

namespace App\Runtime;

use Runtime\Swoole\ServerFactory;
use Runtime\Swoole\SymfonyHttpBridge;
use Swoole\Http\Request;
use Swoole\Http\Response;
use Symfony\Component\HttpKernel\HttpKernelInterface;
use Symfony\Component\HttpKernel\TerminableInterface;
use Symfony\Component\Runtime\RunnerInterface;

/**
 * runtime/swoole's SymfonyRunner, plus what symfony/runtime's FrankenPhpWorkerRunner does between requests:
 * it collects garbage cycles once the GC root buffer is half full, after the response has been sent,
 * so PHP doesn't collect them in the middle of a request.
 */
final readonly class SwooleRunner implements RunnerInterface
{
    public function __construct(
        private ServerFactory $serverFactory,
        private HttpKernelInterface $application,
    ) {
    }

    public function run(): int
    {
        $this->serverFactory->createServer($this->handle(...))->start();

        return 0;
    }

    public function handle(Request $request, Response $response): void
    {
        $sfRequest = SymfonyHttpBridge::convertSwooleRequest($request);
        $sfResponse = $this->application->handle($sfRequest);
        SymfonyHttpBridge::reflectSymfonyResponse(
            $sfResponse,
            $response,
        );

        if ($this->application instanceof TerminableInterface) {
            $this->application->terminate(
                $sfRequest,
                $sfResponse,
            );
        }

        $gc = gc_status();
        if ($gc['roots'] >= $gc['threshold'] / 2) {
            gc_collect_cycles();
        }
    }
}
