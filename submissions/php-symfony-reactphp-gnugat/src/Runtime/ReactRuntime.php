<?php

declare(strict_types=1);

namespace App\Runtime;

use Symfony\Component\HttpKernel\HttpKernelInterface;
use Symfony\Component\Runtime\RunnerInterface;
use Symfony\Component\Runtime\SymfonyRuntime;

/**
 * Symfony's runtime, with ReactRunner for the Symfony kernel: ReactPHP's HTTP server listens on HOST:PORT.
 */
final class ReactRuntime extends SymfonyRuntime
{
    public function getRunner(?object $application): RunnerInterface
    {
        if ($application instanceof HttpKernelInterface) {
            $host = $_SERVER['HOST'] ?? null;
            $port = $_SERVER['PORT'] ?? null;
            if (!\is_string($host) || !\is_string($port)) {
                throw new \LogicException('HOST and PORT must be set (start.sh reads them from the environment)');
            }

            return new ReactRunner(
                $application,
                $host.':'.$port,
            );
        }

        return parent::getRunner($application);
    }
}
