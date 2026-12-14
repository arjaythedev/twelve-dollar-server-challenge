<?php

declare(strict_types=1);

namespace App;

use Symfony\Component\DependencyInjection\Attribute\Autowire;

/**
 * Counts from when start.sh launched the server, so the start time doesn't depend on when the container was built.
 */
final readonly class Uptime
{
    public function __construct(
        #[Autowire('%env(int:APP_STARTED_AT)%')]
        private int $startedAt,
    ) {
    }

    public function seconds(): int
    {
        return time() - $this->startedAt;
    }
}
