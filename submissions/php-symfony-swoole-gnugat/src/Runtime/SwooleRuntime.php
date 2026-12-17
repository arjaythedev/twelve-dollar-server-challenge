<?php

declare(strict_types=1);

namespace App\Runtime;

use Runtime\Swoole\Runtime;
use Runtime\Swoole\ServerFactory;
use Symfony\Component\HttpKernel\HttpKernelInterface;
use Symfony\Component\Runtime\RunnerInterface;

/**
 * runtime/swoole's runtime, with SwooleRunner for the Symfony kernel in place of runtime/swoole's own runner.
 */
final class SwooleRuntime extends Runtime
{
    private readonly ServerFactory $serverFactory;

    /**
     * @param array<string, mixed> $options
     */
    public function __construct(array $options)
    {
        $this->serverFactory = new ServerFactory($options);
        parent::__construct(
            $options,
            $this->serverFactory,
        );
    }

    public function getRunner(?object $application): RunnerInterface
    {
        if ($application instanceof HttpKernelInterface) {
            return new SwooleRunner(
                $this->serverFactory,
                $application,
            );
        }

        return parent::getRunner($application);
    }
}
