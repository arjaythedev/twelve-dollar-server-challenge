<?php

declare(strict_types=1);

namespace App\Runtime;

/**
 * A request ReactRunner can't handle: it answers with this status and closes the connection.
 */
final class BadRequest extends \RuntimeException
{
    public function __construct(
        public readonly int $status,
    ) {
        parent::__construct('HTTP '.$status);
    }
}
