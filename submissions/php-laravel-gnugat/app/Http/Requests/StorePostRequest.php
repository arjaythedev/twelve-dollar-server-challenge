<?php

namespace App\Http\Requests;

use Illuminate\Foundation\Http\FormRequest;

class StorePostRequest extends FormRequest
{
    /**
     * @return array<string, mixed>
     */
    public function rules(): array
    {
        // TrimStrings and ConvertEmptyStringsToNull (global middleware) already turned a blank body into null
        return [
            'body' => ['bail', 'required', 'string', 'max:500'],
        ];
    }

    /**
     * @return array<string, string>
     */
    public function messages(): array
    {
        return [
            'body.required' => 'body is required',
            'body.string' => 'body is required',
            'body.max' => 'body must be at most 500 characters',
        ];
    }

    protected function prepareForValidation(): void
    {
        // Laravel reads a malformed JSON body as an empty one
        if (! json_validate($this->getContent())) {
            abort(400, 'malformed JSON body');
        }
    }
}
