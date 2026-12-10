<?php

namespace App\Models;

use Illuminate\Database\Eloquent\Model;
use Illuminate\Database\Eloquent\Relations\BelongsTo;
use Illuminate\Database\Eloquent\Relations\HasMany;

class Post extends Model
{
    public const UPDATED_AT = null;

    // The schema stores timestamps as UTC text with milliseconds, e.g. 2025-12-31T23:59:19.409Z
    protected $dateFormat = 'Y-m-d\TH:i:s.v\Z';

    protected $fillable = ['body'];

    /**
     * @return BelongsTo<User, $this>
     */
    public function user(): BelongsTo
    {
        return $this->belongsTo(User::class);
    }

    /**
     * @return HasMany<Like, $this>
     */
    public function likes(): HasMany
    {
        return $this->hasMany(Like::class);
    }

    public function resolveRouteBinding($value, $field = null)
    {
        if (preg_match('/^[1-9][0-9]*$/D', (string) $value) !== 1) {
            abort(400, 'invalid post id');
        }

        return parent::resolveRouteBinding($value, $field);
    }
}
