import { Module } from '@nestjs/common';
import { DatasetsController } from './datasets.controller';
import { TablesController } from './tables.controller';
import { UploadsController } from './uploads.controller';

@Module({ controllers: [DatasetsController, TablesController, UploadsController] })
export class DatasetsModule {}
