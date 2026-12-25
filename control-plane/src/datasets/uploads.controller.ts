import { BadRequestException, Controller, Inject, Param, ParseUUIDPipe, Post, Put, Req, HttpCode, PayloadTooLargeException } from '@nestjs/common';
import { randomUUID } from 'node:crypto';
import { createWriteStream } from 'node:fs';
import { mkdir, rm } from 'node:fs/promises';
import { resolve, join } from 'node:path';
import { pipeline } from 'node:stream/promises';
import { Transform } from 'node:stream';
import type { Request } from 'express';
import { OrgRole } from '../generated/prisma/client';
import { DatasetScope, Roles } from '../common/decorators';
import { APP_CONFIG, type AppConfig } from '../config';

const MAX_UPLOAD = 5 * 1024 ** 3;

/** Stands in for SAS upload URLs when running locally: the browser PUTs the file to /api/uploads/... */
@Controller()
export class UploadsController {
  constructor(@Inject(APP_CONFIG) private readonly cfg: AppConfig) {}

  @Post('datasets/:id/upload-url')
  @Roles(OrgRole.OWNER)
  uploadUrl(@Param('id', ParseUUIDPipe) id: string) {
    const name = `${randomUUID()}.csv`;
    return { uploadUrl: `/api/uploads/${id}/${name}`, method: 'PUT', sourceUri: `file://${join(resolve(this.cfg.uploadDir), id, name)}` };
  }

  @Put('uploads/:datasetId/:name')
  @DatasetScope({ param: 'datasetId' })
  @Roles(OrgRole.OWNER)
  @HttpCode(201)
  async upload(@Param('datasetId', ParseUUIDPipe) datasetId: string, @Param('name') name: string, @Req() req: Request) {
    if (!/^[0-9a-f-]{36}\.csv$/i.test(name)) throw new BadRequestException('bad file name');
    const dir = join(resolve(this.cfg.uploadDir), datasetId);
    await mkdir(dir, { recursive: true });
    const file = join(dir, name);
    let size = 0;
    const limit = new Transform({
      transform(chunk, _enc, cb) {
        size += chunk.length;
        cb(size > MAX_UPLOAD ? new PayloadTooLargeException() : null, chunk);
      },
    });
    try {
      await pipeline(req, limit, createWriteStream(file, { flags: 'wx' }));
    } catch (e) {
      await rm(file, { force: true });
      throw e;
    }
    return { size };
  }
}
