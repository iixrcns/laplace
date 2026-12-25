import { Type } from 'class-transformer';
import { ArrayMaxSize, IsArray, IsBoolean, IsEnum, IsInt, IsNumber, IsOptional, IsString, IsUUID, Matches, Max, Min, MinLength, ValidateNested } from 'class-validator';
import { registerDecorator, type ValidationArguments } from 'class-validator';
import { DataType } from '../generated/prisma/client';

const DATE_RE = /^(\d{4})-(\d{2})-(\d{2})$/;
export const MAX_PUBLIC_DOMAIN = 10_000;

/** null when valid; otherwise a message. Domain = array of JSON scalars typed by the column type. */
export function publicDomainError(type: string | undefined, v: unknown): string | null {
  if (!Array.isArray(v)) return 'publicDomain must be an array';
  if (v.length > MAX_PUBLIC_DOMAIN) return `publicDomain has more than ${MAX_PUBLIC_DOMAIN} values`;
  for (const x of v) {
    switch (type) {
      case 'STRING': if (typeof x !== 'string') return 'STRING domain values must be strings'; break;
      case 'BOOL': if (typeof x !== 'boolean') return 'BOOL domain values must be booleans'; break;
      case 'INT64': if (typeof x !== 'number' || !Number.isSafeInteger(x)) return 'INT64 domain values must be integers (|n| <= 2^53-1)'; break;
      case 'FLOAT64': if (typeof x !== 'number' || !Number.isFinite(x)) return 'FLOAT64 domain values must be finite numbers'; break;
      case 'DATE': {
        const m = typeof x === 'string' ? DATE_RE.exec(x) : null;
        const d = m ? new Date(Date.UTC(+m[1], +m[2] - 1, +m[3])) : null;
        if (!m || !d || d.getUTCFullYear() !== +m[1] || d.getUTCMonth() !== +m[2] - 1 || d.getUTCDate() !== +m[3]) return 'DATE domain values must be valid "YYYY-MM-DD" strings';
        break;
      }
      default: if (!['string', 'number', 'boolean'].includes(typeof x)) return 'domain values must be string, number or boolean';
    }
  }
  return null;
}

/** Validates the property against the sibling `type` field of the DTO. */
function IsPublicDomain() {
  return (target: object, key: string) =>
    registerDecorator({
      name: 'isPublicDomain', target: target.constructor, propertyName: key,
      validator: {
        validate: (value: unknown, args: ValidationArguments) => publicDomainError((args.object as { type?: string }).type, value) === null,
        defaultMessage: (args: ValidationArguments) => publicDomainError((args.object as { type?: string }).type, args.value) ?? 'invalid publicDomain',
      },
    });
}

export class CreateDatasetDto {
  @IsUUID() orgId!: string;
  @Matches(/^[a-z][a-z0-9_]{0,62}$/, { message: 'name must be a lowercase identifier (used as PostgreSQL database name)' }) name!: string;
  @IsString() @MinLength(1) privacyUnit!: string;
  /** epsilon x 10^6 */
  @IsInt() @Min(1) epsilonTotalMicro!: number;
  /** delta x 10^12 */
  @IsInt() @Min(0) deltaTotalPico!: number;
  @IsInt() @Min(1) @Max(1024) shardCount!: number;
  @IsOptional() @IsNumber() @Min(0.000001) floatGranularity?: number;
}

export class PolicyDto {
  @IsInt() @Min(1) maxEpsilonPerQuery!: number;
  @IsInt() @Min(0) autoApproveEpsilon!: number;
  @IsInt() @Min(1) defaultMaxGroups!: number;
  @IsInt() @Min(1) defaultMaxRows!: number;
  @IsInt() @Min(1) defaultEpsilonMicro!: number;
  /** delta x 10^12 used when a query does not set delta; default 0 */
  @IsOptional() @IsInt() @Min(0) defaultDeltaPico?: number;
}

export class GrantDto {
  @IsUUID() userId!: string;
}

export class CreateTableDto {
  @Matches(/^[a-z][a-z0-9_]{0,62}$/) name!: string;
  @IsString() @MinLength(1) sourceUri!: string;
}

export class ColumnDto {
  @Matches(/^[a-z][a-z0-9_]{0,62}$/) name!: string;
  @IsEnum(DataType) type!: DataType;
  @IsOptional() @IsBoolean() isPrivacyUnit?: boolean;
  @IsOptional() @IsString() lowerBound?: string;
  @IsOptional() @IsString() upperBound?: string;
  /** Array of JSON scalars typed by `type` (string | number | boolean; dates "YYYY-MM-DD"); null/omitted = none. */
  @IsOptional() @IsPublicDomain() publicDomain?: (string | number | boolean)[] | null;
}

export class SchemaDto {
  @IsArray() @ArrayMaxSize(1024) @ValidateNested({ each: true }) @Type(() => ColumnDto) columns!: ColumnDto[];
}

export class ImportDto {
  /** Omitted = the URI stored on the table (dataset_table.source_uri). */
  @IsOptional() @IsString() @MinLength(1) sourceUri?: string;
}
